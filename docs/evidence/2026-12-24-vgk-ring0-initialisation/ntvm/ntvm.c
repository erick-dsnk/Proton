/*
 * ntvm - run the entry point of a Windows kernel driver at ring 0, in kernel
 * address space, inside a minimal KVM guest.
 *
 * The guest has no firmware, no devices and no operating system. The host
 * maps the driver image, builds page tables, a GDT and an IDT, and enters
 * DriverEntry directly in 64-bit mode. Every imported function resolves to a
 * two-instruction stub that exits to the host, which implements the call or
 * stops the run. Nothing in the driver image is modified beyond what a PE
 * loader does (relocation and import binding).
 *
 * Experimental research prototype. See README.md.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/kvm.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define PAGE          0x1000ull
#define ALIGN_UP(x)   (((x) + PAGE - 1) & ~(PAGE - 1))
#define GUEST_RAM     (1ull << 30)

/* guest virtual layout, all in the kernel half */
#define KUSD_VA       0xfffff78000000000ull   /* KI_USER_SHARED_DATA */
#define KERNEL_VA     0xfffff80000000000ull   /* synthetic ntoskrnl.exe image */
#define STUB_VA       (KERNEL_VA + 0x1000)    /* its code: export stubs, 8 bytes each */
#define STUB_SIZE     0x8000ull
#define DATA_VA       (KERNEL_VA + 0x100000)  /* its data exports */
#define DATA_SIZE     0x10000ull
#define EXPORT_VA     (KERNEL_VA + 0x110000)  /* its export directory */
#define EXPORT_SIZE   0x50000ull
#define KERNEL_SIZE   0x160000ull
#define EXC_VA        0xfffff80000200000ull   /* exception stubs, 8 bytes each */
#define RET_VA        0xfffff80000201000ull   /* return address of DriverEntry */
#define GDT_VA        0xfffff80000210000ull
#define IDT_VA        0xfffff80000211000ull
#define TSS_VA        0xfffff80000212000ull
#define KPCR_VA       0xfffff80000220000ull
#define STACK_TOP     0xfffff80008000000ull
#define STACK_SIZE    0x40000ull
#define IMAGE_VA      0xfffff80010000000ull
#define POOL_VA       0xffffa00000000000ull

#define PORT_IMPORT   0xe0
#define PORT_EXC      0xe1
#define PORT_RETURN   0xe2
#define PORT_THREAD   0xe3
#define THREAD_RET_VA (RET_VA + 8)            /* return address of a system thread routine */
#define PORT_IPI      0xe4
#define IPI_RET_VA    (RET_VA + 16)           /* return address of a KeIpiGenericCall routine */
#define THREAD_STACKS 0xfffff80009000000ull

#define PTE_P         1ull
#define PTE_W         2ull
#define PTE_NX        (1ull << 63)
#define PTE_ADDR      0x000ffffffffff000ull

#define MAX_IMPORTS   4096

/* With -w, the structures the host hands to the driver live at guest-physical
 * addresses that have no memory slot. Every guest access to them exits to the
 * host as MMIO, which logs it and supplies or stores the bytes. */
#define WATCH_PA      0x100000000ull
#define WATCH_SIZE    0x200000ull
#define MAX_WATCHES   64

static u8 *ram;
static u8 *watch_mem;
static u64 watch_next;
static int watch_enabled;
static struct { u64 pa, va, size; char name[48]; unsigned int reads, writes; } watches[MAX_WATCHES];
static unsigned int watch_count;
static u64 phys_next = 0x100000;
static u64 pml4;
static int vcpu;
static struct kvm_run *run;
static int verbose = 1;

static void die( const char *fmt, ... )
{
    va_list ap;
    va_start( ap, fmt );
    fprintf( stderr, "ntvm: " );
    vfprintf( stderr, fmt, ap );
    fprintf( stderr, "\n" );
    va_end( ap );
    exit( 2 );
}

static void out( const char *fmt, ... )
{
    va_list ap;
    va_start( ap, fmt );
    vprintf( fmt, ap );
    va_end( ap );
    fflush( stdout );
}

/* ---- guest memory ---------------------------------------------------- */

static u64 palloc( u64 size )
{
    u64 pa = phys_next;
    phys_next += ALIGN_UP( size );
    if (phys_next > GUEST_RAM) die( "out of guest memory" );
    return pa;
}

static void map_page( u64 va, u64 pa, u64 flags )
{
    u64 *table = (u64 *)(ram + pml4);
    int level;

    for (level = 3; level > 0; level--)
    {
        unsigned int idx = (va >> (12 + 9 * level)) & 511;
        if (!(table[idx] & PTE_P)) table[idx] = palloc( PAGE ) | PTE_P | PTE_W;
        table = (u64 *)(ram + (table[idx] & PTE_ADDR));
    }
    table[(va >> 12) & 511] = pa | flags;
}

static void map_range( u64 va, u64 pa, u64 size, u64 flags )
{
    u64 off;
    for (off = 0; off < size; off += PAGE) map_page( va + off, pa + off, flags );
}

/* allocate zeroed guest memory and map it; returns the host pointer */
static void *map_new( u64 va, u64 size, u64 flags )
{
    u64 pa = palloc( size );
    map_range( va, pa, ALIGN_UP( size ), flags );
    return ram + pa;
}

/* like map_new, for a structure whose accesses are logged when -w is given */
static void *map_obj( u64 va, u64 size, u64 flags, const char *name )
{
    u64 pa;

    if (!watch_enabled) return map_new( va, size, flags );
    if (watch_count == MAX_WATCHES || watch_next + ALIGN_UP( size ) > WATCH_SIZE) die( "watch area exhausted" );
    pa = WATCH_PA + watch_next;
    watch_next += ALIGN_UP( size );
    watches[watch_count].pa = pa;
    watches[watch_count].va = va;
    watches[watch_count].size = ALIGN_UP( size );
    snprintf( watches[watch_count].name, sizeof(watches[0].name), "%s", name );
    watch_count++;
    map_range( va, pa, ALIGN_UP( size ), flags );
    return watch_mem + (pa - WATCH_PA);
}

/* guest virtual address -> host pointer, valid to the end of that page */
static void *gva( u64 va )
{
    u64 *table = (u64 *)(ram + pml4);
    int level;

    if ((int64_t)va >> 47 != 0 && (int64_t)va >> 47 != -1) return NULL;
    for (level = 3; level >= 0; level--)
    {
        u64 entry = table[(va >> (12 + 9 * level)) & 511];
        u64 pa = entry & PTE_ADDR;
        if (!(entry & PTE_P)) return NULL;
        if (!level && pa - WATCH_PA < watch_next) return watch_mem + (pa - WATCH_PA) + (va & (PAGE - 1));
        if (pa >= GUEST_RAM) return NULL;
        if (!level) return ram + pa + (va & (PAGE - 1));
        table = (u64 *)(ram + (entry & PTE_ADDR));
    }
    return NULL;
}

/* guest virtual address -> guest physical address of its page, or ~0 */
static u64 gpa( u64 va )
{
    u64 *table = (u64 *)(ram + pml4);
    int level;

    if ((int64_t)va >> 47 != 0 && (int64_t)va >> 47 != -1) return ~0ull;
    for (level = 3; level >= 0; level--)
    {
        u64 entry = table[(va >> (12 + 9 * level)) & 511];
        if (!(entry & PTE_P)) return ~0ull;
        if (!level) return entry & PTE_ADDR;
        if ((entry & PTE_ADDR) >= GUEST_RAM) return ~0ull;
        table = (u64 *)(ram + (entry & PTE_ADDR));
    }
    return ~0ull;
}

static int gread( u64 va, void *buf, u64 size )
{
    u8 *dst = buf;
    while (size)
    {
        u64 chunk = PAGE - (va & (PAGE - 1));
        u8 *src = gva( va );
        if (!src) return -1;
        if (chunk > size) chunk = size;
        memcpy( dst, src, chunk );
        dst += chunk; va += chunk; size -= chunk;
    }
    return 0;
}

static int gwrite( u64 va, const void *buf, u64 size )
{
    const u8 *src = buf;
    while (size)
    {
        u64 chunk = PAGE - (va & (PAGE - 1));
        u8 *dst = gva( va );
        if (!dst) return -1;
        if (chunk > size) chunk = size;
        memcpy( dst, src, chunk );
        src += chunk; va += chunk; size -= chunk;
    }
    return 0;
}

static u64 gread64( u64 va )
{
    u64 value = 0;
    gread( va, &value, sizeof(value) );
    return value;
}

/* read a guest string for display; wide != 0 for UTF-16 */
static const char *gstr( u64 va, int wide, unsigned int max_chars )
{
    static char buf[4][512];
    static int slot;
    char *p = buf[slot = (slot + 1) & 3];
    unsigned int i;

    for (i = 0; i < max_chars && i < sizeof(buf[0]) - 1; i++)
    {
        u16 c = 0;
        if (gread( va + i * (wide ? 2 : 1), &c, wide ? 2 : 1 )) { strcpy( p + i, "<bad>" ); return p; }
        if (!c) break;
        p[i] = ((c >= 0x20 && c < 0x7f) || c == '\n') ? c : '?';
    }
    p[i] = 0;
    return p;
}

/* ---- kernel pool ------------------------------------------------------ */

static u64 pool_next = POOL_VA;

static u64 pool_alloc( u64 size )
{
    u64 va = pool_next;
    if (!size) size = 1;
    map_new( va, size, PTE_P | PTE_W | PTE_NX );
    pool_next += ALIGN_UP( size ) + PAGE;   /* leave an unmapped page between allocations */
    return va;
}

static u64 pool_obj( u64 size, const char *name )
{
    u64 va = pool_next;
    map_obj( va, size, PTE_P | PTE_W | PTE_NX, name );
    pool_next += ALIGN_UP( size ) + PAGE;
    return va;
}

/* ---- imports ---------------------------------------------------------- */

struct import
{
    char name[64];
    char dll[32];
    u64 va;
    int is_data;
    unsigned int calls;
};

static struct import imports[MAX_IMPORTS];
struct module;
static void map_module_image( struct module *m );
static unsigned int import_count;

static u64 image_base, image_size;

static const char *where( u64 addr )
{
    static char buf[4][48];
    static int slot;
    char *p = buf[slot = (slot + 1) & 3];

    if (addr - image_base < image_size) snprintf( p, sizeof(buf[0]), "image+%#" PRIx64, addr - image_base );
    else snprintf( p, sizeof(buf[0]), "%#" PRIx64, addr );
    return p;
}

struct data_export { const char *name; unsigned int size; u64 value; int pointer_to_object; unsigned int reserve; };

static struct data_export data_exports[] =
{
    { "KeNumberProcessors",     4, 1 },                    /* the guest has one processor */
    { "MmHighestUserAddress",   8, 0x00007ffffffeffffull },
    { "MmUserProbeAddress",     8, 0x00007fffffff0000ull },
    { "MmSystemRangeStart",     8, 0xffff800000000000ull },
    { "KdDebuggerEnabled",      1, 0 },
    { "KdDebuggerNotPresent",   1, 1 },
    { "KdEnteredDebugger",      1, 0 },
    { "MmSectionObjectType",    8, 0, 1 },
    /* tables of HAL entry points: reserved and zero, their contents are not modelled */
    { "HalDispatchTable",       8, 0, 0, 0x200 },
    { "HalPrivateDispatchTable", 8, 0, 0, 0x400 },
    { "InitSafeBootMode",       4, 0 },
    { "NtBuildNumber",          4, 0xf0000000 | 19045 },
    { "PsThreadType",           8, 0, 1 },
    { "PsProcessType",          8, 0, 1 },
    { "IoFileObjectType",       8, 0, 1 },
    { "IoDriverObjectType",     8, 0, 1 },
    { "IoDeviceObjectType",     8, 0, 1 },
    { "ExEventObjectType",      8, 0, 1 },
    { "ExSemaphoreObjectType",  8, 0, 1 },
    { "SeTokenObjectType",      8, 0, 1 },
    { "PsInitialSystemProcess", 8, 0, 1 },
};

/* ---- synthetic modules ---------------------------------------------------
 * ntoskrnl.exe, and one more image for every other module a driver imports from
 * (hal.dll, cng.sys, ...), as the Windows loader would have them loaded. Each is a
 * PE image with headers, export stubs, data exports and an export directory. */

#define MAX_MODULES   8
#define EXTRA_VA      0xfffff80001000000ull   /* modules other than ntoskrnl.exe, 1 MiB apart */

struct module
{
    char dll[32];                 /* lower case */
    char path[160];
    u64 base, size;
    u64 stub_base, stub_next, stub_end;
    u64 data_next, data_end;
    u64 export_base, export_size;
    unsigned int cap;             /* most exports */
    unsigned int *stub_import;    /* stub number -> imports[] index */
    unsigned int *order;          /* export table index -> imports[] index */
    unsigned int count;
};

static struct module modules[MAX_MODULES];
static unsigned int module_count;

static void load_export_names( const char *path, const char *dll );

static struct module *get_module( const char *dll )
{
    struct module *m;
    char name[32], list[64];
    unsigned int i;

    for (i = 0; i < sizeof(name) - 1 && dll[i]; i++) name[i] = dll[i] >= 'A' && dll[i] <= 'Z' ? dll[i] + 32 : dll[i];
    name[i] = 0;
    for (i = 0; i < module_count; i++) if (!strcmp( modules[i].dll, name )) return &modules[i];
    if (module_count == MAX_MODULES) die( "too many modules" );
    m = &modules[module_count];
    strcpy( m->dll, name );
    if (!module_count)
    {
        m->base = KERNEL_VA; m->size = KERNEL_SIZE; m->cap = MAX_IMPORTS;
        m->stub_base = STUB_VA; m->stub_end = STUB_VA + STUB_SIZE;
        m->data_next = DATA_VA; m->data_end = DATA_VA + DATA_SIZE - 0x100;
        m->export_base = EXPORT_VA; m->export_size = EXPORT_SIZE;
    }
    else
    {
        m->base = EXTRA_VA + (module_count - 1) * 0x100000ull; m->size = 0x30000; m->cap = 1024;
        m->stub_base = m->base + 0x1000; m->stub_end = m->base + 0x5000;
        m->data_next = m->base + 0x8000; m->data_end = m->base + 0x9000;
        m->export_base = m->base + 0x10000; m->export_size = 0x20000;
    }
    m->stub_next = m->stub_base;
    m->stub_import = calloc( m->cap, sizeof(unsigned int) );
    m->order = calloc( m->cap, sizeof(unsigned int) );
    snprintf( m->path, sizeof(m->path), "\\SystemRoot\\%s\\%s",
              strstr( name, ".sys" ) ? "System32\\drivers" : "system32", name );
    module_count++;
    map_module_image( m );
    if (module_count > 1)
    {
        snprintf( list, sizeof(list), "%s.exports", name );
        load_export_names( list, name );
    }
    return m;
}

static u64 import_address( const char *dll, const char *name, int data_hint )
{
    struct module *m = get_module( dll );
    struct import *imp;
    unsigned int i;

    for (i = 0; i < import_count; i++)
        if (!strcmp( imports[i].name, name ) && !strcmp( imports[i].dll, m->dll )) return imports[i].va;

    if (import_count == MAX_IMPORTS) die( "too many imports" );
    imp = &imports[import_count];
    snprintf( imp->name, sizeof(imp->name), "%s", name );
    snprintf( imp->dll, sizeof(imp->dll), "%s", m->dll );

    for (i = 0; m == &modules[0] && i < sizeof(data_exports) / sizeof(data_exports[0]); i++)
    {
        const struct data_export *d = &data_exports[i];
        u64 value = d->value;

        if (strcmp( d->name, name )) continue;
        /* an opaque kernel object: the variable holds a pointer to a zeroed pool allocation */
        if (d->pointer_to_object) value = pool_obj( 0x400, d->name );
        imp->is_data = 1;
        imp->va = m->data_next;
        m->data_next += d->reserve ? d->reserve : 16;
        if (m->data_next > m->data_end || gwrite( imp->va, &value, d->size )) die( "data export area exhausted" );
        import_count++;
        return imp->va;
    }

    if (data_hint)   /* a data export with no modelled value: zero */
    {
        imp->is_data = 1;
        imp->va = m->data_next;
        m->data_next += 16;
        if (m->data_next > m->data_end) die( "data export area exhausted" );
        import_count++;
        return imp->va;
    }

    /* a function: "out %al, $PORT_IMPORT; ret". It clobbers no register. */
    imp->va = m->stub_next;
    {
        static const u8 stub[8] = { 0xe6, PORT_IMPORT, 0xc3, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc };
        if (imp->va + 8 > m->stub_end || gwrite( imp->va, stub, sizeof(stub) )) die( "stub area of %s exhausted", m->dll );
    }
    m->stub_import[(imp->va - m->stub_base) / 8] = import_count;
    m->stub_next += 8;
    import_count++;
    return imp->va;
}

/* the import a stub address belongs to, or NULL */
static struct import *stub_import( u64 rip )
{
    unsigned int i;
    for (i = 0; i < module_count; i++)
        if (rip >= modules[i].stub_base && rip < modules[i].stub_next)
            return &imports[modules[i].stub_import[(rip - modules[i].stub_base) / 8]];
    return NULL;
}

static int in_stub_area( u64 rip )
{
    unsigned int i;
    for (i = 0; i < module_count; i++) if (rip >= modules[i].stub_base && rip < modules[i].stub_end) return 1;
    return 0;
}

static int compare_exports( const void *a, const void *b )
{
    return strcmp( imports[*(const unsigned int *)a].name, imports[*(const unsigned int *)b].name );
}

/* every name in the list becomes an export of the module */
static void load_export_names( const char *path, const char *dll )
{
    char line[128], name[64], kind[16];
    unsigned int count = 0;
    FILE *f = fopen( path, "r" );

    if (!f)
    {
        if (!strstr( path, ".extra." )) out( "note: no export list %s; %s exports only what the driver imports\n", path, dll );
        return;
    }
    while (fgets( line, sizeof(line), f ))
    {
        int n = sscanf( line, "%63s %15s", name, kind );
        if (n < 1 || name[0] == '#') continue;
        import_address( dll, name, n == 2 && !strcmp( kind, "data" ) );
        count++;
    }
    fclose( f );
    out( "module: %u export names for %s from %s\n", count, dll, path );
}

static void map_module_image( struct module *m )
{
    int kernel = m == &modules[0];
    u64 data_base = m->data_next, data_size = kernel ? DATA_SIZE : 0x1000, stub_size = m->stub_end - m->stub_base;
    const struct { const char *name; u32 va, size, chars; } sections[3] =
    {
        { ".text",  m->stub_base - m->base,   stub_size,      0x60000020 },
        { ".data",  data_base - m->base,      data_size,      0xc0000040 },
        { ".edata", m->export_base - m->base, m->export_size, 0x40000040 },
    };
    u8 *hdr, *nt, *opt;
    u64 q;
    u32 v, i;

    hdr = kernel ? map_obj( m->base, PAGE, PTE_P | PTE_NX, "KernelImageHeaders" ) : map_new( m->base, PAGE, PTE_P | PTE_NX );
    nt = hdr + 0x80; opt = nt + 24;
    map_new( m->stub_base, stub_size, PTE_P );
    map_new( m->stub_end, data_base - m->stub_end, PTE_P | PTE_NX );   /* zero fill, so the image has no hole */
    if (kernel) map_obj( data_base, data_size, PTE_P | PTE_W | PTE_NX, "KernelImageData" );
    else map_new( data_base, data_size, PTE_P | PTE_W | PTE_NX );
    if (data_base + data_size < m->export_base)
        map_new( data_base + data_size, m->export_base - data_base - data_size, PTE_P | PTE_NX );

    v = 0x5a4d;            memcpy( hdr, &v, 2 );
    v = 0x80;              memcpy( hdr + 0x3c, &v, 4 );
    v = 0x4550;            memcpy( nt, &v, 4 );
    v = 0x8664;            memcpy( nt + 4, &v, 2 );
    v = 3;                 memcpy( nt + 6, &v, 2 );            /* NumberOfSections */
    v = 0xf0;              memcpy( nt + 20, &v, 2 );           /* SizeOfOptionalHeader */
    v = kernel ? 0x22 : 0x2022; memcpy( nt + 22, &v, 2 );      /* executable, large address aware, DLL */
    v = 0x20b;             memcpy( opt, &v, 2 );
    v = stub_size;         memcpy( opt + 4, &v, 4 );           /* SizeOfCode */
    v = sections[0].va;    memcpy( opt + 20, &v, 4 );          /* BaseOfCode */
    q = m->base;           memcpy( opt + 24, &q, 8 );          /* ImageBase */
    v = PAGE;              memcpy( opt + 32, &v, 4 );          /* SectionAlignment */
                           memcpy( opt + 36, &v, 4 );          /* FileAlignment */
                           memcpy( opt + 60, &v, 4 );          /* SizeOfHeaders */
    v = 10;                memcpy( opt + 40, &v, 2 );          /* MajorOperatingSystemVersion */
                           memcpy( opt + 48, &v, 2 );          /* MajorSubsystemVersion */
    v = m->size;           memcpy( opt + 56, &v, 4 );          /* SizeOfImage */
    v = 1;                 memcpy( opt + 68, &v, 2 );          /* Subsystem: native */
    v = 16;                memcpy( opt + 108, &v, 4 );         /* NumberOfRvaAndSizes */
    v = sections[2].va;    memcpy( opt + 112, &v, 4 );         /* export directory */
    v = m->export_size;    memcpy( opt + 116, &v, 4 );
    for (i = 0; i < 3; i++)
    {
        u8 *sec = opt + 0xf0 + i * 40;
        strncpy( (char *)sec, sections[i].name, 8 );
        memcpy( sec + 8, &sections[i].size, 4 );
        memcpy( sec + 12, &sections[i].va, 4 );
        memcpy( sec + 16, &sections[i].size, 4 );
        memcpy( sec + 20, &sections[i].va, 4 );
        memcpy( sec + 36, &sections[i].chars, 4 );
    }
}

/* called once every export is known, after the driver's imports are bound */
static void build_module_exports( struct module *m )
{
    int kernel = m == &modules[0];
    u32 funcs_off = 0x1000, names_off = funcs_off + m->cap * 4, ords_off = names_off + m->cap * 4;
    u32 str_base = ALIGN_UP( ords_off + m->cap * 2 ), str_size = m->export_size - str_base;
    u8 *dir, *funcs, *names, *ords, *strings;
    u32 i, v, str_off = 0, base = m->export_base - m->base;

    for (i = 0; i < import_count; i++) if (!strcmp( imports[i].dll, m->dll )) m->order[m->count++] = i;
    qsort( m->order, m->count, sizeof(m->order[0]), compare_exports );

    if (kernel)
    {
        dir   = map_obj( m->export_base, PAGE, PTE_P | PTE_NX, "KernelExportDirectory" );
        funcs = map_obj( m->export_base + funcs_off, m->cap * 4, PTE_P | PTE_NX, "KernelExportAddresses" );
    }
    else
    {
        char label[64];
        snprintf( label, sizeof(label), "%.31s export directory", m->dll );
        dir   = map_obj( m->export_base, PAGE, PTE_P | PTE_NX, label );
        funcs = map_new( m->export_base + funcs_off, m->cap * 4, PTE_P | PTE_NX );
    }
    names   = map_new( m->export_base + names_off, m->cap * 4, PTE_P | PTE_NX );
    ords    = map_new( m->export_base + ords_off, m->cap * 2, PTE_P | PTE_NX );
    strings = map_new( m->export_base + str_base, str_size, PTE_P | PTE_NX );

    strcpy( (char *)dir + 0x40, m->dll );
    v = base + 0x40;       memcpy( dir + 12, &v, 4 );          /* Name */
    v = 1;                 memcpy( dir + 16, &v, 4 );          /* Base */
    v = m->count;          memcpy( dir + 20, &v, 4 );          /* NumberOfFunctions */
                           memcpy( dir + 24, &v, 4 );          /* NumberOfNames */
    v = base + funcs_off;  memcpy( dir + 28, &v, 4 );          /* AddressOfFunctions */
    v = base + names_off;  memcpy( dir + 32, &v, 4 );          /* AddressOfNames */
    v = base + ords_off;   memcpy( dir + 36, &v, 4 );          /* AddressOfNameOrdinals */

    for (i = 0; i < m->count; i++)
    {
        const struct import *imp = &imports[m->order[i]];
        u16 ord = i;

        v = imp->va - m->base;              memcpy( funcs + i * 4, &v, 4 );
        v = base + str_base + str_off;      memcpy( names + i * 4, &v, 4 );
        memcpy( ords + i * 2, &ord, 2 );
        if (str_off + strlen( imp->name ) + 1 > str_size) die( "export name area exhausted" );
        strcpy( (char *)strings + str_off, imp->name );
        str_off += strlen( imp->name ) + 1;
    }
    out( "module: synthetic %s at %#" PRIx64 "-%#" PRIx64 " with %u exports\n", m->dll, m->base, m->base + m->size, m->count );
}

/* ---- PE loader -------------------------------------------------------- */

static u16 rd16( const u8 *p ) { u16 v; memcpy( &v, p, 2 ); return v; }
static u32 rd32( const u8 *p ) { u32 v; memcpy( &v, p, 4 ); return v; }
static u64 rd64( const u8 *p ) { u64 v; memcpy( &v, p, 8 ); return v; }

static u64 entry_point;

static void load_image( const char *path )
{
    const u8 *file, *nt, *opt, *sec;
    u8 *img;
    struct stat st;
    u64 pa, preferred, delta;
    u32 i, nsec, headers, dir_va, dir_size;
    unsigned int nfunc = 0, ndata = 0;
    int fd;

    if ((fd = open( path, O_RDONLY )) < 0 || fstat( fd, &st )) die( "cannot open %s: %s", path, strerror(errno) );
    if ((file = mmap( NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0 )) == MAP_FAILED) die( "mmap failed" );
    close( fd );

    if (st.st_size < 0x400 || rd16( file ) != 0x5a4d) die( "%s is not a PE file", path );
    nt = file + rd32( file + 0x3c );
    if (rd32( nt ) != 0x4550 || rd16( nt + 4 ) != 0x8664) die( "%s is not an x86-64 PE file", path );
    nsec = rd16( nt + 6 );
    opt = nt + 24;
    if (rd16( opt ) != 0x20b) die( "%s is not PE32+", path );
    sec = opt + rd16( nt + 20 );
    preferred = rd64( opt + 24 );
    image_size = ALIGN_UP( rd32( opt + 56 ) );
    headers = rd32( opt + 60 );
    image_base = IMAGE_VA;
    delta = image_base - preferred;

    pa = palloc( image_size );
    img = ram + pa;
    memcpy( img, file, headers );
    map_range( image_base, pa, ALIGN_UP( headers ), PTE_P | PTE_NX );

    for (i = 0; i < nsec; i++)
    {
        const u8 *s = sec + i * 40;
        u32 vsize = rd32( s + 8 ), va = rd32( s + 12 ), raw = rd32( s + 16 ), ptr = rd32( s + 20 );
        u32 chars = rd32( s + 36 );
        u64 flags = PTE_P;

        if (!vsize) vsize = raw;
        if ((u64)va + vsize > image_size) die( "section %u outside the image", i );
        if (raw > vsize) raw = vsize;
        if (raw && (u64)ptr + raw <= (u64)st.st_size) memcpy( img + va, file + ptr, raw );
        if (chars & 0x80000000) flags |= PTE_W;
        if (!(chars & 0x20000000)) flags |= PTE_NX;
        map_range( image_base + va, pa + va, ALIGN_UP( vsize ), flags );
        if (verbose > 1)
            out( "  section %-8.8s rva %#x size %#x %s%s\n", s, va, vsize,
                 (chars & 0x20000000) ? "x" : "-", (chars & 0x80000000) ? "w" : "-" );
    }

    /* base relocations */
    dir_va = rd32( opt + 112 + 5 * 8 );
    dir_size = rd32( opt + 112 + 5 * 8 + 4 );
    if (delta && (rd16( nt + 22 ) & 1)) die( "image has its relocations stripped" );
    for (i = 0; delta && i + 8 <= dir_size; )
    {
        u32 block_va = rd32( img + dir_va + i ), block_size = rd32( img + dir_va + i + 4 ), j;
        if (block_size < 8) break;
        for (j = 8; j + 2 <= block_size; j += 2)
        {
            u16 e = rd16( img + dir_va + i + j );
            u8 *target = img + block_va + (e & 0xfff);
            if (e >> 12 == 10) { u64 v = rd64( target ) + delta; memcpy( target, &v, 8 ); }
            else if (e >> 12 == 3) { u32 v = rd32( target ) + (u32)delta; memcpy( target, &v, 4 ); }
            else if (e >> 12) die( "unsupported relocation type %u", e >> 12 );
        }
        i += block_size;
    }

    /* imports */
    dir_va = rd32( opt + 112 + 1 * 8 );
    for (i = 0; dir_va; i += 20)
    {
        const u8 *desc = img + dir_va + i;
        u32 lookup = rd32( desc ), name_rva = rd32( desc + 12 ), iat = rd32( desc + 16 ), j;
        const char *dll;

        if (!name_rva) break;
        dll = (const char *)img + name_rva;
        if (!lookup) lookup = iat;
        for (j = 0; ; j += 8)
        {
            u64 thunk = rd64( img + lookup + j ), va;
            char ordinal[32];
            const char *name;

            if (!thunk) break;
            if (thunk >> 63) { snprintf( ordinal, sizeof(ordinal), "#%u", (unsigned int)(thunk & 0xffff) ); name = ordinal; }
            else name = (const char *)img + thunk + 2;
            va = import_address( dll, name, 0 );
            memcpy( img + iat + j, &va, 8 );
            if (stub_import( va )) nfunc++; else ndata++;
        }
    }

    entry_point = image_base + rd32( opt + 16 );
    munmap( (void *)file, st.st_size );
    out( "image: %s mapped at %#" PRIx64 "-%#" PRIx64 " (preferred %#" PRIx64 "), entry %s, %u function and %u data imports\n",
         path, image_base, image_base + image_size, preferred, where( entry_point ), nfunc, ndata );
}

/* ---- shared user data -------------------------------------------------- */

static u8 *kusd;
static struct timespec start_time;
static int entry_returned;

static void kusd_update(void)
{
    struct timespec now, real;
    u64 ms, interrupt_time, system_time;
    u32 lo; int32_t hi;

    clock_gettime( CLOCK_MONOTONIC, &now );
    clock_gettime( CLOCK_REALTIME, &real );
    interrupt_time = (u64)now.tv_sec * 10000000ull + now.tv_nsec / 100;
    ms = interrupt_time / 10000;
    system_time = ((u64)real.tv_sec + 11644473600ull) * 10000000ull + real.tv_nsec / 100;

#define KSYSTEM_TIME( off, value ) do { \
        lo = (u32)(value); hi = (int32_t)((value) >> 32); \
        memcpy( kusd + (off) + 8, &hi, 4 ); memcpy( kusd + (off), &lo, 4 ); memcpy( kusd + (off) + 4, &hi, 4 ); \
    } while (0)
    KSYSTEM_TIME( 0x008, interrupt_time );
    KSYSTEM_TIME( 0x014, system_time );
    KSYSTEM_TIME( 0x320, ms );
#undef KSYSTEM_TIME
}

static void kusd_init(void)
{
    static const u16 root[] = { 'C', ':', '\\', 'W', 'i', 'n', 'd', 'o', 'w', 's', 0 };
    u32 v;
    u64 q;

    kusd = map_obj( KUSD_VA, PAGE, PTE_P | PTE_NX, "SharedUserData" );    /* read-only for the guest, as on Windows */
    /* one tick is one millisecond, the same convention Wine uses */
    v = 1 << 24;          memcpy( kusd + 0x004, &v, 4 );   /* TickCountMultiplier */
    v = 0x8664;           memcpy( kusd + 0x02c, &v, 2 );   /* ImageNumberLow */
                          memcpy( kusd + 0x02e, &v, 2 );   /* ImageNumberHigh */
    memcpy( kusd + 0x030, root, sizeof(root) );            /* NtSystemRoot */
    v = 2 * 1024 * 1024;  memcpy( kusd + 0x244, &v, 4 );   /* LargePageMinimum */
    v = 19045;            memcpy( kusd + 0x260, &v, 4 );   /* NtBuildNumber */
    v = 1;                memcpy( kusd + 0x264, &v, 4 );   /* NtProductType: workstation */
    kusd[0x268] = 1;                                       /* ProductTypeIsValid */
    v = 9;                memcpy( kusd + 0x26a, &v, 2 );   /* NativeProcessorArchitecture: AMD64 */
    v = 10;               memcpy( kusd + 0x26c, &v, 4 );   /* NtMajorVersion */
    v = GUEST_RAM / PAGE; memcpy( kusd + 0x2e8, &v, 4 );   /* NumberOfPhysicalPages */
    q = 10000000;         memcpy( kusd + 0x300, &q, 8 );   /* QpcFrequency */
    v = 1;                memcpy( kusd + 0x3c0, &v, 4 );   /* ActiveProcessorCount */
                          memcpy( kusd + 0x3c4, &v, 2 );   /* ActiveGroupCount */
    kusd_update();
}

/* ---- host implementations of imported functions ------------------------- */

static struct kvm_regs regs;

static u64 arg( unsigned int n )   /* n counts from 0; valid on entry to an import stub */
{
    switch (n)
    {
    case 0: return regs.rcx;
    case 1: return regs.rdx;
    case 2: return regs.r8;
    case 3: return regs.r9;
    default: return gread64( regs.rsp + 8 + n * 8 );
    }
}

/* printf for guest callers. The format and string arguments are read from guest
 * memory; variadic arguments come from the call registers and stack, or from a
 * va_list when one is given. Output is UTF-16 code units. Returns the length. */
static unsigned int format_guest( u16 *dst, unsigned int max, u64 fmt_va, int wide_fmt, unsigned int n, u64 va_list )
{
    unsigned int len = 0, k = 0, i, j, cw = wide_fmt ? 2 : 1;
    char spec[40], piece[128];
    u64 pos = fmt_va;

#define NEXT_ARG()  (va_list ? gread64( va_list + 8 * k++ ) : arg( n++ ))
#define PUT( ch )   do { if (len < max) dst[len] = (ch); len++; } while (0)
#define FMT_CHAR( c ) do { (c) = 0; if (gread( pos, &(c), cw )) (c) = 0; } while (0)
    for (;;)
    {
        int left = 0, width = -1, prec = -1, size = 0, wide_arg;
        u16 c;

        FMT_CHAR( c ); pos += cw;
        if (!c) break;
        if (c != '%') { PUT( c ); continue; }
        FMT_CHAR( c ); pos += cw;
        if (c == '%') { PUT( '%' ); continue; }
        j = 0;
        spec[j++] = '%';
        for (; c && strchr( "-+ #0", c ); pos += cw)
        {
            if (c == '-') left = 1;
            if (j < 8) spec[j++] = c;
            FMT_CHAR( c );
        }
        if (c == '*') { width = (int)NEXT_ARG(); if (width < 0) { left = 1; width = -width; } FMT_CHAR( c ); pos += cw; }
        else for (; c >= '0' && c <= '9'; pos += cw) { width = (width < 0 ? 0 : width * 10) + c - '0'; FMT_CHAR( c ); }
        if (c == '.')
        {
            FMT_CHAR( c ); pos += cw;
            prec = 0;
            if (c == '*') { prec = (int)NEXT_ARG(); FMT_CHAR( c ); pos += cw; }
            else for (; c >= '0' && c <= '9'; pos += cw) { prec = prec * 10 + c - '0'; FMT_CHAR( c ); }
        }
        for (;; pos += cw)   /* size prefixes: 0 default, 1 short/narrow, 2 long/wide, 3 64-bit */
        {
            u16 c1 = 0, c2 = 0;
            if (c == 'l') size = size == 2 ? 3 : 2;
            else if (c == 'w') size = 2;
            else if (c == 'h') size = 1;
            else if (c == 'z' || c == 'j' || c == 't') size = 3;
            else if (c == 'I')
            {
                gread( pos, &c1, cw ); gread( pos + cw, &c2, cw );
                size = 3;
                if ((c1 == '6' && c2 == '4') || (c1 == '3' && c2 == '2')) { if (c1 == '3') size = 0; pos += 2 * cw; }
            }
            else break;
            FMT_CHAR( c );
        }
        /* c is the conversion; pos is just past it */
        switch (c)
        {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p':
        {
            u64 v = NEXT_ARG();
            if (c == 'p') { size = 3; c = 'X'; if (prec < 0) prec = 16; }
            if (size != 3) v = (c == 'd' || c == 'i') ? (u64)(int64_t)(int32_t)v : (u32)v;
            if (size == 1) v = (c == 'd' || c == 'i') ? (u64)(int64_t)(int16_t)v : (u16)v;
            if (width > 100) width = 100;
            if (prec > 100) prec = 100;
            spec[j] = 0;
            if (width >= 0) j += snprintf( spec + j, 8, "%d", width );
            if (prec >= 0) j += snprintf( spec + j, 8, ".%d", prec );
            spec[j++] = 'l'; spec[j++] = 'l'; spec[j++] = c; spec[j] = 0;
            snprintf( piece, sizeof(piece), spec, (unsigned long long)v );
            for (i = 0; piece[i]; i++) PUT( (u8)piece[i] );
            break;
        }
        case 'c': case 'C':
            PUT( (u16)NEXT_ARG() );
            break;
        case 's': case 'S': case 'Z':
        {
            u64 str = NEXT_ARG();
            unsigned int count = 0, limit = prec >= 0 ? (unsigned int)prec : ~0u;
            u16 ch;

            wide_arg = size == 2 ? 1 : size == 1 ? 0 : (c == 'S') ? !wide_fmt : wide_fmt;
            if (c == 'Z')   /* %wZ UNICODE_STRING, %Z ANSI_STRING */
            {
                u16 bytes = 0;
                wide_arg = size == 2;
                if (str) gread( str, &bytes, 2 );
                if (limit > bytes / (wide_arg ? 2u : 1u)) limit = bytes / (wide_arg ? 2u : 1u);
                str = str ? gread64( str + 8 ) : 0;
            }
            if (!str) { str = 0; limit = 0; for (i = 0; "(null)"[i]; i++) PUT( "(null)"[i] ); break; }
            while (count < limit) { ch = 0; if (gread( str + count * (wide_arg ? 2 : 1), &ch, wide_arg ? 2 : 1 ) || !ch) break; count++; }
            for (i = count; !left && (int)i < width; i++) PUT( ' ' );
            for (i = 0; i < count; i++) { ch = 0; gread( str + i * (wide_arg ? 2 : 1), &ch, wide_arg ? 2 : 1 ); PUT( ch ); }
            for (i = count; left && (int)i < width; i++) PUT( ' ' );
            break;
        }
        case 0:
            goto done;
        default:
            PUT( '%' ); PUT( c );
            break;
        }
    }
done:
#undef NEXT_ARG
#undef PUT
#undef FMT_CHAR
    return len;
}

static u16 fmt_buf[8192];

static void guest_printf( u64 fmt_va, unsigned int first_arg )
{
    unsigned int len = format_guest( fmt_buf, 8192, fmt_va, 0, first_arg, 0 ), i;

    if (len > 8192) len = 8192;
    out( "  | " );
    for (i = 0; i < len; i++)
    {
        u16 c = fmt_buf[i];
        if (c == '\n') out( i + 1 < len ? "\n  | " : "" );
        else out( "%c", c >= 0x20 && c < 0x7f ? c : '?' );
    }
    out( "\n" );
}

/* store a formatted result; returns the value the C runtime function returns */
static void store_formatted( u64 dst, u64 size, u64 count, unsigned int len, int width, int secure )
{
    u64 limit = size, i;
    u16 zero = 0;
    u8 b;

    if (len > 8192) len = 8192;
    if (verbose)
    {
        out( "  formatted: \"" );
        for (i = 0; i < len; i++) out( "%c", fmt_buf[i] >= 0x20 && fmt_buf[i] < 0x7f ? fmt_buf[i] : '?' );
        out( "\"\n" );
    }
    if (!dst || !size) { regs.rax = (u32)-1; return; }
    if (secure)
    {
        /* _s functions: the result and its terminator must fit, unless count asks for truncation */
        if (count != ~0ull && count < limit - 1) limit = count + 1;
        if (len >= limit)
        {
            if (count == ~0ull || count < size - 1)   /* _TRUNCATE, or an explicit shorter count */
            {
                for (i = 0; i + 1 < limit; i++) { if (width == 2) gwrite( dst + i * 2, &fmt_buf[i], 2 ); else { b = fmt_buf[i]; gwrite( dst + i, &b, 1 ); } }
                gwrite( dst + (limit - 1) * width, &zero, width );
            }
            else gwrite( dst, &zero, width );
            regs.rax = (u32)-1;
            return;
        }
    }
    else if (len > limit) { len = limit; regs.rax = (u32)-1; }
    else regs.rax = len;
    for (i = 0; i < len; i++) { if (width == 2) gwrite( dst + i * 2, &fmt_buf[i], 2 ); else { b = fmt_buf[i]; gwrite( dst + i, &b, 1 ); } }
    if (secure || len < limit) gwrite( dst + len * width, &zero, width );
    if (secure) regs.rax = len;
}

typedef int (*impl_fn)(void);   /* returns 0 when the call was implemented; rax is the result */

static int impl_DbgPrint(void)   { guest_printf( arg( 0 ), 1 ); regs.rax = 0; return 0; }
static int impl_DbgPrintEx(void) { guest_printf( arg( 2 ), 3 ); regs.rax = 0; return 0; }

/* With -w, the buffer a driver allocates for a system information query whose size it
 * has just been told is placed in watched memory, so reads of the answer are logged. */
static u32 pending_info_len;

static int impl_ExAllocatePoolWithTag(void)
{
    if (watch_enabled && pending_info_len && arg( 1 ) == pending_info_len && watch_count < MAX_WATCHES - 4)
        regs.rax = pool_obj( arg( 1 ), "SystemInformation" );
    else regs.rax = pool_alloc( arg( 1 ) );
    return 0;
}
static int impl_ExAllocatePool(void)        { regs.rax = pool_alloc( arg( 1 ) ); return 0; }
/* the bump allocator never reuses memory; freed blocks simply stay mapped */
static int impl_ExFreePoolWithTag(void)     { regs.rax = 0; return 0; }

static int impl_KeQueryActiveProcessorCountEx(void) { regs.rax = 1; return 0; }
static u8 irql;   /* one processor, one thread: the interrupt request level is a host variable */

static int impl_KeGetCurrentIrql(void) { regs.rax = irql; return 0; }
static int impl_KfRaiseIrql(void)      { regs.rax = irql; irql = (u8)arg( 0 ); return 0; }
static int impl_KeLowerIrql(void)      { irql = (u8)arg( 0 ); regs.rax = 0; return 0; }
static int impl_KeGetCurrentProcessorNumberEx(void)
{
    u8 number[8] = { 0 };   /* PROCESSOR_NUMBER: group 0, number 0 */
    if (arg( 0 )) gwrite( arg( 0 ), number, 4 );
    regs.rax = 0;
    return 0;
}

static int impl_RtlInitUnicodeString(void)
{
    u64 us = arg( 0 ), src = arg( 1 );
    u16 len = 0, c, hdr[2];

    if (src) for (;; len += 2) { if (gread( src + len, &c, 2 ) || !c || len >= 0xfffc) break; }
    hdr[0] = len; hdr[1] = src ? len + 2 : 0;
    gwrite( us, hdr, 4 );
    gwrite( us + 8, &src, 8 );
    regs.rax = 0;
    return 0;
}

static int impl_strlen(void)
{
    u64 len = 0; u8 c;
    while (!gread( arg( 0 ) + len, &c, 1 ) && c) len++;
    regs.rax = len;
    return 0;
}

static int impl_wcslen(void)
{
    u64 len = 0; u16 c;
    while (!gread( arg( 0 ) + len * 2, &c, 2 ) && c) len++;
    regs.rax = len;
    return 0;
}

static int impl_RtlPcToFileHeader(void)
{
    u64 pc = arg( 0 ), base = 0;

    unsigned int i;

    for (i = 0; i < module_count; i++) if (pc - modules[i].base < modules[i].size) base = modules[i].base;
    if (pc - image_base < image_size) base = image_base;
    if (arg( 1 )) gwrite( arg( 1 ), &base, 8 );
    regs.rax = base;
    return 0;
}

static int impl_RtlDuplicateUnicodeString(void)
{
    u64 flags = arg( 0 ), src = arg( 1 ), dst = arg( 2 ), buffer = 0, from = 0;
    u16 len = 0, hdr[2] = { 0, 0 };
    static u8 tmp[0x10002];

    if (flags & ~3ull || !src || !dst || gread( src, &len, 2 )) { regs.rax = 0xc000000d; return 0; }
    from = gread64( src + 8 );
    if (len || (flags & 2))   /* 1: null-terminate, 2: allocate even for an empty string */
    {
        if (len && gread( from, tmp, len )) { regs.rax = 0xc0000005; return 0; }
        tmp[len] = tmp[len + 1] = 0;
        buffer = pool_alloc( len + 2 );
        gwrite( buffer, tmp, len + 2 );
        hdr[0] = len;
        hdr[1] = (flags & 1) ? len + 2 : len;
    }
    gwrite( dst, hdr, 4 );
    gwrite( dst + 8, &buffer, 8 );
    regs.rax = 0;
    return 0;
}

/* ---- time ---- */

static u64 system_time_now(void)
{
    struct timespec real;
    clock_gettime( CLOCK_REALTIME, &real );
    return ((u64)real.tv_sec + 11644473600ull) * 10000000ull + real.tv_nsec / 100;
}

static int impl_ExSystemTimeToLocalTime(void)
{
    u64 t = gread64( arg( 0 ) ), bias = 0;
    memcpy( &bias, kusd + 0x20, 4 );   /* TimeZoneBias; the guest runs in UTC */
    memcpy( (u8 *)&bias + 4, kusd + 0x24, 4 );
    t -= bias;
    gwrite( arg( 1 ), &t, 8 );
    regs.rax = 0;
    return 0;
}

static int impl_KeQuerySystemTimePrecise(void)
{
    u64 t = system_time_now();
    gwrite( arg( 0 ), &t, 8 );
    regs.rax = 0;
    return 0;
}

static int impl_KeQueryPerformanceCounter(void)
{
    struct timespec now;
    u64 freq = 10000000;
    clock_gettime( CLOCK_MONOTONIC, &now );
    if (arg( 0 )) gwrite( arg( 0 ), &freq, 8 );
    regs.rax = (u64)now.tv_sec * 10000000ull + now.tv_nsec / 100;
    return 0;
}

static int impl_RtlTimeToTimeFields(void)
{
    u64 t = gread64( arg( 0 ) ), days, rem;
    int64_t z, era, doe, yoe, doy, mp, y, m, d;
    int16_t f[8];

    days = t / 864000000000ull;
    rem = t % 864000000000ull;
    z = (int64_t)days - 134774 + 719468;   /* days since 0000-03-01 */
    era = z / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = yoe + era * 400 + (m <= 2);
    f[0] = y; f[1] = m; f[2] = d;
    f[3] = rem / 36000000000ull;
    f[4] = rem / 600000000ull % 60;
    f[5] = rem / 10000000ull % 60;
    f[6] = rem / 10000ull % 1000;
    f[7] = (days + 1) % 7;                 /* 1601-01-01 was a Monday */
    gwrite( arg( 1 ), f, sizeof(f) );
    regs.rax = 0;
    return 0;
}

/* ---- C runtime ---- */

static int impl_strcmp(void)
{
    u64 a = arg( 0 ), b = arg( 1 );
    u8 x = 0, y = 0;
    for (;; a++, b++)
    {
        if (gread( a, &x, 1 ) || gread( b, &y, 1 )) return -1;
        if (x != y || !x) break;
    }
    regs.rax = (u32)(x < y ? -1 : x > y);
    return 0;
}

static int impl_strchr(void)
{
    u64 a = arg( 0 );
    u8 c;
    for (;; a++)
    {
        if (gread( a, &c, 1 )) return -1;
        if (c == (u8)arg( 1 )) { regs.rax = a; return 0; }
        if (!c) { regs.rax = 0; return 0; }
    }
}

static int impl_strnlen(void)
{
    u64 len = 0; u8 c;
    while (len < arg( 1 ) && !gread( arg( 0 ) + len, &c, 1 ) && c) len++;
    regs.rax = len;
    return 0;
}

/* strcpy_s / strncpy_s / wcscpy_s / wcscat_s; count is the most characters to copy */
static int copy_string_s( u64 dst, u64 size, u64 src, u64 count, int width, int append )
{
    u64 pos = 0, i;
    u16 c = 0;

    regs.rax = 22;   /* EINVAL */
    if (!dst || !size) return 0;
    if (!src) { gwrite( dst, &c, width ); return 0; }
    if (append)
        for (;; pos++)
        {
            if (pos == size) { c = 0; gwrite( dst, &c, width ); return 0; }
            if (gread( dst + pos * width, &c, width )) return -1;
            if (!c) break;
        }
    for (i = 0; ; i++)
    {
        c = 0;
        if (i < count && gread( src + i * width, &c, width )) return -1;
        if (pos + i == size)
        {
            c = 0; gwrite( dst, &c, width );
            regs.rax = 34;   /* ERANGE */
            return 0;
        }
        if (gwrite( dst + (pos + i) * width, &c, width )) return -1;
        if (!c) break;
    }
    regs.rax = 0;
    return 0;
}

static int impl_strcpy_s(void)  { return copy_string_s( arg( 0 ), arg( 1 ), arg( 2 ), ~0ull, 1, 0 ); }
static int impl_strncpy_s(void) { return copy_string_s( arg( 0 ), arg( 1 ), arg( 2 ), arg( 3 ), 1, 0 ); }
static int impl_wcscpy_s(void)  { return copy_string_s( arg( 0 ), arg( 1 ), arg( 2 ), ~0ull, 2, 0 ); }
static int impl_wcscat_s(void)  { return copy_string_s( arg( 0 ), arg( 1 ), arg( 2 ), ~0ull, 2, 1 ); }

static int impl_RtlCompareMemory(void)
{
    u64 i; u8 x, y;
    for (i = 0; i < arg( 2 ); i++)
    {
        if (gread( arg( 0 ) + i, &x, 1 ) || gread( arg( 1 ) + i, &y, 1 )) return -1;
        if (x != y) break;
    }
    regs.rax = i;
    return 0;
}

static int impl_RtlFreeUnicodeString(void)
{
    u8 zero[16] = { 0 };
    if (arg( 0 )) gwrite( arg( 0 ), zero, sizeof(zero) );
    regs.rax = 0;
    return 0;
}

/* ---- objects that are only initialised (layouts from wdm.h) ---- */

static void init_dispatcher_header( u64 obj, u8 type, u8 size_in_dwords, u32 state )
{
    u8 hdr[0x18] = { 0 };
    u64 list = obj + 8;

    hdr[0] = type; hdr[2] = size_in_dwords;
    memcpy( hdr + 4, &state, 4 );
    memcpy( hdr + 8, &list, 8 ); memcpy( hdr + 16, &list, 8 );   /* empty WaitListHead */
    gwrite( obj, hdr, sizeof(hdr) );
}

static int impl_KeInitializeEvent(void)
{
    init_dispatcher_header( arg( 0 ), (u8)arg( 1 ), 6, (u8)arg( 2 ) != 0 );   /* type 0 notification, 1 synchronization */
    regs.rax = 0;
    return 0;
}

static int impl_zero_pointer(void)   /* KeInitializeSpinLock, ExInitializePushLock, ExInitializeRundownProtection */
{
    u64 zero = 0;
    gwrite( arg( 0 ), &zero, 8 );
    regs.rax = 0;
    return 0;
}

static u64 current_process, current_thread;

static int impl_PsGetCurrentProcessId(void) { regs.rax = 4; return 0; }      /* the System process */
static int impl_PsGetCurrentThreadId(void);
static int impl_IoGetCurrentProcess(void)   { regs.rax = current_process; return 0; }
static int impl_ExGetPreviousMode(void)     { regs.rax = 0; return 0; }      /* KernelMode */

static int impl_swprintf_s(void)    /* (buffer, size, format, ...) */
{
    unsigned int len = format_guest( fmt_buf, 8192, arg( 2 ), 1, 3, 0 );
    store_formatted( arg( 0 ), arg( 1 ), arg( 1 ) - 1, len, 2, 1 );
    return 0;
}

static int impl_snprintf_s(void)    /* (buffer, size, count, format, ...) */
{
    unsigned int len = format_guest( fmt_buf, 8192, arg( 3 ), 0, 4, 0 );
    store_formatted( arg( 0 ), arg( 1 ), arg( 2 ), len, 1, 1 );
    return 0;
}

static int impl_vsnwprintf(void)    /* (buffer, count, format, va_list) */
{
    unsigned int len = format_guest( fmt_buf, 8192, arg( 2 ), 1, 0, arg( 3 ) );
    store_formatted( arg( 0 ), arg( 1 ), 0, len, 2, 0 );
    return 0;
}

/* ---- files: a sandbox directory on the host stands for the guest's volumes ---- */

#define MAX_HANDLES 64
#define HANDLE_BASE 0xffffffff80000100ull   /* kernel handles have the top bit set */

static const char *sandbox_root;
static struct { int used, fd, is_dir, kind; u64 object; char path[600]; } handles[MAX_HANDLES];   /* kind 0 file, 1 thread */

/* \??\C:\dir\file -> <root>/C/dir/file. Returns 0 on success. Names are case-sensitive here. */
static int sandbox_path( u64 oa, char *path, unsigned int size )
{
    u64 us = gread64( oa + 0x10 );
    u16 bytes = 0, c;
    char name[512];
    unsigned int i, n = 0, len;
    const char *rest;

    if (gread64( oa + 8 )) return -1;                       /* RootDirectory-relative opens are not modelled */
    if (!us || gread( us, &bytes, 2 )) return -1;
    for (i = 0; i < bytes / 2u && n < sizeof(name) - 1; i++)
    {
        if (gread( gread64( us + 8 ) + i * 2, &c, 2 ) || c >= 0x80) return -1;
        name[n++] = c == '\\' ? '/' : c;
    }
    name[n] = 0;
    if (strstr( name, "/../" ) || (n >= 3 && !strcmp( name + n - 3, "/.." ))) return -1;
    if ((!strncmp( name, "/?\?/", 4 ) || !strncmp( name, "/DosDevices/", 12 )) && (rest = strchr( name + 1, '/' )) &&
        rest[1] && rest[2] == ':')
        len = snprintf( path, size, "%s/%c%s", sandbox_root, rest[1] & ~0x20, rest + 3 );
    else if (!strncmp( name, "/SystemRoot", 11 ) && (!name[11] || name[11] == '/'))
        len = snprintf( path, size, "%s/C/Windows%s", sandbox_root, name + 11 );
    else return -1;
    if (len >= size) return -1;
    while (len > 1 && path[len - 1] == '/') path[--len] = 0;
    return 0;
}

static int impl_IoCreateFileEx(void)
{
    u64 iosb = arg( 3 ), handle, info = 1;
    u32 access = arg( 1 ), disposition = arg( 7 ), options = arg( 8 ), status = 0;
    struct stat st;
    char path[600] = "";
    int fd = -1, exists, flags, slot;

    if (!sandbox_root) return -1;
    if (sandbox_path( arg( 2 ), path, sizeof(path) )) status = 0xc000003a;   /* STATUS_OBJECT_PATH_NOT_FOUND */
    else
    {
        exists = !stat( path, &st );
        if (exists && disposition == 2) status = 0xc0000035;                 /* FILE_CREATE: STATUS_OBJECT_NAME_COLLISION */
        else if (!exists && (disposition == 1 || disposition == 4)) status = 0xc0000034;   /* STATUS_OBJECT_NAME_NOT_FOUND */
        else if (exists && S_ISDIR( st.st_mode ) && (options & 0x40)) status = 0xc00000ba; /* STATUS_FILE_IS_A_DIRECTORY */
        else if (exists && !S_ISDIR( st.st_mode ) && (options & 1)) status = 0xc0000103;   /* STATUS_NOT_A_DIRECTORY */
        else if ((options & 1) || (exists && S_ISDIR( st.st_mode )))
        {
            if (!exists) { if (mkdir( path, 0755 )) status = 0xc000003a; else info = 2; }
            if (!status && (fd = open( path, O_RDONLY | O_DIRECTORY | O_CLOEXEC )) < 0) status = 0xc0000022;
        }
        else
        {
            flags = (access & 0x40000000 || access & 0x10000000 || access & 0x6) ? O_RDWR : O_RDONLY;
            if (!exists) { flags |= O_CREAT | O_EXCL; info = 2; }
            else if (disposition == 0 || disposition == 4 || disposition == 5) { flags |= O_TRUNC; info = disposition ? 3 : 0; }
            if ((fd = open( path, flags | O_CLOEXEC, 0644 )) < 0)
                status = errno == ENOENT ? 0xc000003a : 0xc0000022;
        }
    }
    for (slot = 0; !status && slot < MAX_HANDLES && handles[slot].used; slot++) ;
    if (!status && slot == MAX_HANDLES) { close( fd ); status = 0xc000009a; }   /* STATUS_INSUFFICIENT_RESOURCES */
    if (!status)
    {
        handles[slot].used = 1;
        handles[slot].kind = 0;
        handles[slot].fd = fd;
        handles[slot].is_dir = !!(options & 1);
        snprintf( handles[slot].path, sizeof(handles[slot].path), "%s", path );
        handle = HANDLE_BASE + slot * 4;
        gwrite( arg( 0 ), &handle, 8 );
    }
    else info = 0;
    if (iosb) { u64 s64 = status; gwrite( iosb, &s64, 8 ); gwrite( iosb + 8, &info, 8 ); }
    out( "  file: %s -> status %08x%s\n", status == 0xc000003a && !path[0] ? "(unmapped name)" : path, status,
         info == 2 ? " (created)" : "" );
    regs.rax = status;
    return 0;
}

static int handle_slot( u64 handle )
{
    u64 slot = (handle - HANDLE_BASE) / 4;
    return (handle >= HANDLE_BASE && !(handle & 3) && slot < MAX_HANDLES && handles[slot].used) ? (int)slot : -1;
}

static int file_io( int write_op )   /* (handle, event, apc, context, iosb, buffer, length, offset*, key) */
{
    static u8 buf[0x10000];
    int slot = handle_slot( arg( 0 ) );
    u64 iosb = arg( 4 ), buffer = arg( 5 ), done = 0, offset = ~0ull, s64;
    u32 length = arg( 6 ), status = 0;

    if (!sandbox_root) return -1;
    if (arg( 7 )) offset = gread64( arg( 7 ) );
    if (slot < 0 || handles[slot].kind || handles[slot].is_dir) status = 0xc0000008;   /* STATUS_INVALID_HANDLE */
    while (!status && done < length)
    {
        u32 chunk = length - done > sizeof(buf) ? sizeof(buf) : length - done;
        ssize_t n;

        if (write_op)
        {
            if (gread( buffer + done, buf, chunk )) { status = 0xc0000005; break; }
            n = (int64_t)offset >= 0 ? pwrite( handles[slot].fd, buf, chunk, offset + done )
                                     : write( handles[slot].fd, buf, chunk );
        }
        else
        {
            n = (int64_t)offset >= 0 ? pread( handles[slot].fd, buf, chunk, offset + done )
                                     : read( handles[slot].fd, buf, chunk );
            if (n > 0 && gwrite( buffer + done, buf, n )) { status = 0xc0000005; break; }
        }
        if (n < 0) { status = 0xc0000185; break; }   /* STATUS_IO_DEVICE_ERROR */
        if (!n) break;
        done += n;
    }
    if (!status && !write_op && !done && length) status = 0xc0000011;   /* STATUS_END_OF_FILE */
    s64 = status;
    if (iosb) { gwrite( iosb, &s64, 8 ); gwrite( iosb + 8, &done, 8 ); }
    regs.rax = status;
    return 0;
}

static int impl_ZwWriteFile(void) { return file_io( 1 ); }
static int impl_ZwReadFile(void)  { return file_io( 0 ); }

static int impl_ZwFlushBuffersFile(void)
{
    int slot = handle_slot( arg( 0 ) );
    u64 s64 = slot < 0 ? 0xc0000008 : 0, zero = 0;

    if (!sandbox_root) return -1;
    if (slot >= 0 && !handles[slot].kind) fsync( handles[slot].fd );
    if (arg( 1 )) { gwrite( arg( 1 ), &s64, 8 ); gwrite( arg( 1 ) + 8, &zero, 8 ); }
    regs.rax = s64;
    return 0;
}

static int impl_ZwClose(void)
{
    int slot = handle_slot( arg( 0 ) );

    if (slot < 0) { regs.rax = 0xc0000008; return 0; }
    if (!handles[slot].kind) close( handles[slot].fd );
    handles[slot].used = 0;
    regs.rax = 0;
    return 0;
}

/* ---- synchronisation, for one thread on one processor: nothing ever contends ---- */

static int impl_KeAcquireSpinLockRaiseToDpc(void)
{
    u64 one = 1;
    gwrite( arg( 0 ), &one, 8 );
    regs.rax = irql;
    irql = 2;   /* DISPATCH_LEVEL */
    return 0;
}

static int impl_KeReleaseSpinLock(void)
{
    u64 zero = 0;
    gwrite( arg( 0 ), &zero, 8 );
    irql = (u8)arg( 1 );
    regs.rax = 0;
    return 0;
}

static int impl_KeAcquireSpinLockAtDpcLevel(void)   { u64 v = 1; gwrite( arg( 0 ), &v, 8 ); regs.rax = 0; return 0; }
static int impl_KeReleaseSpinLockFromDpcLevel(void) { u64 v = 0; gwrite( arg( 0 ), &v, 8 ); regs.rax = 0; return 0; }

/* EX_PUSH_LOCK: bit 0 is "locked" */
static int impl_ExAcquirePushLockExclusiveEx(void)  { u64 v = 1; gwrite( arg( 0 ), &v, 8 ); regs.rax = 0; return 0; }
static int impl_ExReleasePushLockExclusiveEx(void)  { u64 v = 0; gwrite( arg( 0 ), &v, 8 ); regs.rax = 0; return 0; }

static unsigned int critical_region_depth;
static int impl_KeEnterCriticalRegion(void) { critical_region_depth++; regs.rax = 0; return 0; }
static int impl_KeLeaveCriticalRegion(void) { if (critical_region_depth) critical_region_depth--; regs.rax = 0; return 0; }
static int impl_KeAreAllApcsDisabled(void)  { regs.rax = irql >= 1; return 0; }

/* FAST_MUTEX { Count, Owner, Contention, Event, OldIrql } */
static int impl_KeInitializeGuardedMutex(void)
{
    u8 m[0x38] = { 0 };
    m[0] = 1;                                         /* Count: free */
    gwrite( arg( 0 ), m, sizeof(m) );
    init_dispatcher_header( arg( 0 ) + 0x18, 1, 6, 0 );   /* synchronization event */
    regs.rax = 0;
    return 0;
}

static int impl_KeAcquireGuardedMutex(void)
{
    u32 count = 0;
    gwrite( arg( 0 ), &count, 4 );
    gwrite( arg( 0 ) + 8, &current_thread, 8 );
    regs.rax = 0;
    return 0;
}

static int impl_KeReleaseGuardedMutex(void)
{
    u32 count = 1; u64 owner = 0;
    gwrite( arg( 0 ) + 8, &owner, 8 );
    gwrite( arg( 0 ), &count, 4 );
    regs.rax = 0;
    return 0;
}

/* KMUTANT { Header, MutantListEntry, OwnerThread, Abandoned, ApcDisable } */
static int impl_KeInitializeMutex(void)
{
    u8 rest[0x20] = { 0 };
    u64 list = arg( 0 ) + 0x18;
    init_dispatcher_header( arg( 0 ), 2, 14, 1 );
    memcpy( rest, &list, 8 ); memcpy( rest + 8, &list, 8 );
    rest[0x19] = 1;                                   /* ApcDisable */
    gwrite( arg( 0 ) + 0x18, rest, sizeof(rest) );
    regs.rax = 0;
    return 0;
}

/* KTIMER { Header, DueTime, TimerListEntry, Dpc, Processor, Period } */
static int init_timer( u8 type )
{
    u8 rest[0x28] = { 0 };
    init_dispatcher_header( arg( 0 ), type, 16, 0 );
    gwrite( arg( 0 ) + 0x18, rest, sizeof(rest) );
    regs.rax = 0;
    return 0;
}
static int impl_KeInitializeTimer(void)   { return init_timer( 8 ); }
static int impl_KeInitializeTimerEx(void) { return init_timer( arg( 1 ) ? 9 : 8 ); }

/* KDPC { Type, Importance, Number, DpcListEntry, ProcessorHistory, DeferredRoutine, DeferredContext, ..., DpcData } */
static int impl_KeInitializeDpc(void)
{
    u8 dpc[0x40] = { 0 };
    u64 routine = arg( 1 ), context = arg( 2 );
    dpc[0] = 19; dpc[1] = 1;                          /* DpcObject, MediumImportance */
    memcpy( dpc + 0x18, &routine, 8 );
    memcpy( dpc + 0x20, &context, 8 );
    gwrite( arg( 0 ), dpc, sizeof(dpc) );
    regs.rax = 0;
    return 0;
}

/* KBUGCHECK_REASON_CALLBACK_RECORD { Entry, CallbackRoutine, Component, Checksum, Reason, State }.
 * The guest has no bug check path, so a registered callback is recorded and never called. */
static int impl_KeRegisterBugCheckReasonCallback(void)
{
    u64 rec = arg( 0 ), routine = arg( 1 ), component = arg( 3 ), list = rec;
    u32 reason = arg( 2 );
    u8 state = 1;                                     /* BufferInserted */
    gwrite( rec, &list, 8 ); gwrite( rec + 8, &list, 8 );
    gwrite( rec + 0x10, &routine, 8 );
    gwrite( rec + 0x18, &component, 8 );
    gwrite( rec + 0x28, &reason, 4 );
    gwrite( rec + 0x2c, &state, 1 );
    regs.rax = 1;
    return 0;
}

static int impl_KeDeregisterBugCheckReasonCallback(void)
{
    u8 state = 0;
    gread( arg( 0 ) + 0x2c, &state, 1 );
    regs.rax = state == 1;
    state = 0;
    gwrite( arg( 0 ) + 0x2c, &state, 1 );
    return 0;
}

/* EX_RUNDOWN_REF: bit 0 is "rundown active", the rest counts references in steps of 2.
 * The cache-aware variant is opaque to drivers; here it is one such counter in pool. */
static int rundown_acquire( u64 ref, u64 count )
{
    u64 v = gread64( ref );
    if (v & 1) { regs.rax = 0; return 0; }
    v += 2 * count;
    gwrite( ref, &v, 8 );
    regs.rax = 1;
    return 0;
}

static int rundown_release( u64 ref, u64 count )
{
    u64 v = gread64( ref );
    if (!(v & 1) && v >= 2 * count) v -= 2 * count;
    gwrite( ref, &v, 8 );
    regs.rax = 0;
    return 0;
}

static int rundown_wait( u64 ref )
{
    u64 v = gread64( ref );
    if (v & ~1ull) return -1;   /* would block until another thread releases: no scheduler yet */
    v = 1;
    gwrite( ref, &v, 8 );
    regs.rax = 0;
    return 0;
}

static int impl_ExAllocateCacheAwareRundownProtection(void) { regs.rax = pool_alloc( 8 ); return 0; }
static int impl_ExFreeCacheAwareRundownProtection(void)     { regs.rax = 0; return 0; }
static int impl_ExAcquireRundownProtection(void)                { return rundown_acquire( arg( 0 ), 1 ); }
static int impl_ExAcquireRundownProtectionCacheAwareEx(void)    { return rundown_acquire( arg( 0 ), (u32)arg( 1 ) ); }
static int impl_ExReleaseRundownProtection(void)                { return rundown_release( arg( 0 ), 1 ); }
static int impl_ExReleaseRundownProtectionCacheAwareEx(void)    { return rundown_release( arg( 0 ), (u32)arg( 1 ) ); }
static int impl_ExWaitForRundownProtectionRelease(void)         { return rundown_wait( arg( 0 ) ); }

/* ---- timers: due times are kept by the host and checked on every tick ---- */

#define MAX_TIMERS 64
static struct { u64 timer, due, period_ms, dpc; int active; } timers[MAX_TIMERS];

static u64 monotonic_100ns(void)
{
    struct timespec now;
    clock_gettime( CLOCK_MONOTONIC, &now );
    return (u64)now.tv_sec * 10000000ull + now.tv_nsec / 100;
}

static int timer_cancel( u64 timer )
{
    int i, was = 0;
    for (i = 0; i < MAX_TIMERS; i++)
        if (timers[i].active && timers[i].timer == timer) { timers[i].active = 0; was = 1; }
    return was;
}

static int set_timer( u64 timer, int64_t due, u32 period_ms, u64 dpc )
{
    u32 state = 0;
    int i, was = timer_cancel( timer );

    for (i = 0; i < MAX_TIMERS && timers[i].active; i++) ;
    if (i == MAX_TIMERS) return -1;
    timers[i].active = 1;
    timers[i].timer = timer;
    /* negative: relative, in 100 ns; positive: absolute system time */
    timers[i].due = due < 0 ? monotonic_100ns() - due : monotonic_100ns() + ((u64)due > system_time_now() ? (u64)due - system_time_now() : 0);
    timers[i].period_ms = period_ms;
    timers[i].dpc = dpc;
    gwrite( timer + 4, &state, 4 );   /* SignalState */
    regs.rax = was;
    return 0;
}

static int impl_KeSetTimerEx(void)  { return set_timer( arg( 0 ), arg( 1 ), arg( 2 ), arg( 3 ) ); }
static int impl_KeSetTimer(void)    { return set_timer( arg( 0 ), arg( 1 ), 0, arg( 2 ) ); }
static int impl_KeCancelTimer(void) { regs.rax = timer_cancel( arg( 0 ) ); return 0; }

/* returns the guest address of a deferred procedure call that is due, or 0 */
static u64 timers_expire(void)
{
    u64 now = monotonic_100ns();
    u32 state = 1;
    int i;

    for (i = 0; i < MAX_TIMERS; i++)
    {
        if (!timers[i].active || timers[i].due > now) continue;
        gwrite( timers[i].timer + 4, &state, 4 );
        if (timers[i].period_ms) timers[i].due += timers[i].period_ms * 10000ull;
        else timers[i].active = 0;
        if (timers[i].dpc) return timers[i].dpc;
    }
    return 0;
}

/* ---- memory descriptor lists (MDL layout from wdm.h) ----
 * { Next, Size, MdlFlags, Process, MappedSystemVa, StartVa, ByteCount, ByteOffset, page frame numbers[] } */

#define MAPPING_VA 0xffffb00000000000ull
static u64 mapping_next = MAPPING_VA;

static u32 mdl_pages( u64 va, u64 length ) { return ((va & (PAGE - 1)) + length + PAGE - 1) / PAGE; }

static int impl_IoAllocateMdl(void)   /* (VirtualAddress, Length, SecondaryBuffer, ChargeQuota, Irp) */
{
    u64 va = arg( 0 ), start = va & ~(PAGE - 1), mdl;
    u32 length = arg( 1 ), offset = va & (PAGE - 1);
    u16 size = 0x30 + 8 * mdl_pages( va, length );

    if (arg( 4 )) return -1;          /* attaching to an IRP is not modelled */
    mdl = pool_alloc( size );
    gwrite( mdl + 8, &size, 2 );
    gwrite( mdl + 0x20, &start, 8 );
    gwrite( mdl + 0x28, &length, 4 );
    gwrite( mdl + 0x2c, &offset, 4 );
    regs.rax = mdl;
    return 0;
}

static int impl_IoFreeMdl(void) { regs.rax = 0; return 0; }

static int impl_MmBuildMdlForNonPagedPool(void)
{
    u64 mdl = arg( 0 ), start = gread64( mdl + 0x20 ), mapped;
    u32 length = 0, offset = 0, i;
    u16 flags = 0;

    gread( mdl + 0x28, &length, 4 ); gread( mdl + 0x2c, &offset, 4 ); gread( mdl + 0xa, &flags, 2 );
    for (i = 0; i < mdl_pages( start + offset, length ); i++)
    {
        u64 pfn = gpa( start + i * PAGE );
        if (pfn == ~0ull) return -1;  /* Windows would bug check: the range is not resident */
        pfn >>= 12;
        gwrite( mdl + 0x30 + i * 8, &pfn, 8 );
    }
    flags |= 0x4;                     /* MDL_SOURCE_IS_NONPAGED_POOL */
    mapped = start + offset;
    gwrite( mdl + 0xa, &flags, 2 );
    gwrite( mdl + 0x18, &mapped, 8 );
    regs.rax = 0;
    return 0;
}

static int impl_MmMapLockedPagesSpecifyCache(void)   /* (Mdl, AccessMode, CacheType, RequestedAddress, BugCheckOnFailure, Priority) */
{
    u64 mdl = arg( 0 ), base;
    u32 length = 0, offset = 0, i, count;
    u16 flags = 0;

    if ((u8)arg( 1 )) return -1;      /* a user-mode mapping needs a process address space */
    gread( mdl + 0x28, &length, 4 ); gread( mdl + 0x2c, &offset, 4 ); gread( mdl + 0xa, &flags, 2 );
    count = mdl_pages( offset, length );
    base = mapping_next;
    mapping_next += (count + 1) * PAGE;
    for (i = 0; i < count; i++)
    {
        u64 pfn = gread64( mdl + 0x30 + i * 8 );
        if (pfn >= GUEST_RAM / PAGE) return -1;
        map_page( base + i * PAGE, pfn * PAGE, PTE_P | PTE_W | PTE_NX );
    }
    flags |= 0x1;                     /* MDL_MAPPED_TO_SYSTEM_VA */
    base += offset;
    gwrite( mdl + 0xa, &flags, 2 );
    gwrite( mdl + 0x18, &base, 8 );
    regs.rax = base;
    return 0;
}

/* ---- threads and waits ----
 * One processor. A thread runs until it blocks in a wait, ends, or is preempted on a
 * tick while below DISPATCH_LEVEL. Objects are signalled when SignalState > 0. */

#define MAX_THREADS 16
enum { T_FREE, T_READY, T_WAITING, T_DONE };

static struct thread
{
    int state;
    struct kvm_regs regs;
    struct kvm_xsave xsave;
    u64 object;
    u32 id;
    u8 irql;
    int priority;
    u64 ipi_return;      /* caller of KeIpiGenericCall while its routine runs */
    u8 ipi_irql;
    u64 wait[8];
    unsigned int wait_count;
    int wait_any, has_deadline;
    u64 deadline;
} threads[MAX_THREADS];

static int cur_thread;
static u8 *kpcr_mem;
static struct kvm_xsave initial_xsave;
static u64 run_limit_100ns, run_start_100ns;

static int32_t signal_state( u64 obj ) { int32_t v = 0; gread( obj + 4, &v, 4 ); return v; }

static void wait_satisfied( struct thread *t, u64 obj )
{
    u8 type = 0;
    int32_t v = signal_state( obj );

    gread( obj, &type, 1 );
    if (type == 1 || type == 9) v = 0;                    /* synchronization event or timer: auto-reset */
    else if (type == 2) { v--; gwrite( obj + 0x28, &t->object, 8 ); }   /* mutant: take ownership */
    else if (type == 5) v--;                              /* semaphore */
    else return;
    gwrite( obj + 4, &v, 4 );
}

/* returns 1 and the wait status when the thread's wait is over */
static int wait_over( struct thread *t, u64 *status )
{
    unsigned int i, signalled = 0;

    for (i = 0; i < t->wait_count; i++)
    {
        if (signal_state( t->wait[i] ) <= 0) continue;
        signalled++;
        if (t->wait_any) { wait_satisfied( t, t->wait[i] ); *status = i; return 1; }
    }
    if (t->wait_count && signalled == t->wait_count)
    {
        for (i = 0; i < t->wait_count; i++) wait_satisfied( t, t->wait[i] );
        *status = 0;
        return 1;
    }
    if (t->has_deadline && monotonic_100ns() >= t->deadline) { *status = t->wait_count ? 0x102 : 0; return 1; }   /* STATUS_TIMEOUT */
    return 0;
}

/* start a wait for the current thread; returns 0 with rax set if it is over at once, 1 if the thread blocks */
static int begin_wait( const u64 *objs, unsigned int count, int any, u64 timeout_ptr )
{
    struct thread *t = &threads[cur_thread];
    u64 status;

    if (count > 8) return -1;
    memcpy( t->wait, objs, count * sizeof(u64) );
    t->wait_count = count;
    t->wait_any = any;
    t->has_deadline = timeout_ptr != 0;
    if (timeout_ptr)
    {
        int64_t v = gread64( timeout_ptr );
        u64 now = monotonic_100ns(), sys = system_time_now();
        t->deadline = v < 0 ? now - v : now + ((u64)v > sys ? (u64)v - sys : 0);
    }
    if (wait_over( t, &status )) { regs.rax = status; return 0; }
    if (irql >= 2) return -1;   /* a blocking wait at DISPATCH_LEVEL is a bug check on Windows */
    return 1;
}

/* pick the next thread and load it. 0: running; 1: nothing can ever run; 2: a timer DPC is due; 3: time limit */
static int reschedule(void)
{
    int i, n;

    if (threads[cur_thread].state != T_DONE) ioctl( vcpu, KVM_GET_XSAVE, &threads[cur_thread].xsave );
    threads[cur_thread].irql = irql;
    for (;;)
    {
        int can_wake = 0;

        if (timers_expire()) return 2;
        for (i = 0; i < MAX_THREADS; i++)
        {
            u64 status;
            if (threads[i].state != T_WAITING) continue;
            if (wait_over( &threads[i], &status )) { threads[i].regs.rax = status; threads[i].state = T_READY; }
            else if (threads[i].has_deadline) can_wake = 1;
        }
        for (n = 1; n <= MAX_THREADS; n++)
        {
            i = (cur_thread + n) % MAX_THREADS;
            if (threads[i].state != T_READY) continue;
            cur_thread = i;
            regs = threads[i].regs;
            irql = threads[i].irql;
            memcpy( kpcr_mem + 0x188, &threads[i].object, 8 );   /* KPRCB.CurrentThread */
            if (ioctl( vcpu, KVM_SET_REGS, &regs ) < 0) die( "KVM_SET_REGS: %s", strerror(errno) );
            if (ioctl( vcpu, KVM_SET_XSAVE, &threads[i].xsave ) < 0) die( "KVM_SET_XSAVE: %s", strerror(errno) );
            return 0;
        }
        for (i = 0; i < MAX_TIMERS; i++) if (timers[i].active) can_wake = 1;
        if (!can_wake) return 1;
        if (monotonic_100ns() - run_start_100ns >= run_limit_100ns) return 3;
        usleep( 500 );
    }
}

static int other_thread_ready(void)
{
    int i;
    u64 status;
    for (i = 0; i < MAX_THREADS; i++)
    {
        if (i == cur_thread) continue;
        if (threads[i].state == T_READY) return 1;
        if (threads[i].state == T_WAITING && (threads[i].has_deadline || threads[i].wait_count))
        {
            /* peek without consuming: only the deadline and plain signals are checked */
            unsigned int k, hit = 0;
            for (k = 0; k < threads[i].wait_count; k++) if (signal_state( threads[i].wait[k] ) > 0) hit++;
            if ((threads[i].wait_any && hit) || (threads[i].wait_count && hit == threads[i].wait_count)) return 1;
            if (threads[i].has_deadline && monotonic_100ns() >= threads[i].deadline) return 1;
        }
    }
    (void)status;
    return 0;
}

static int live_threads(void)
{
    int i, n = 0;
    for (i = 0; i < MAX_THREADS; i++) if (threads[i].state == T_READY || threads[i].state == T_WAITING) n++;
    return n;
}

static int impl_PsGetCurrentThreadId(void) { regs.rax = threads[cur_thread].id; return 0; }

static int impl_PsCreateSystemThread(void)   /* (Handle*, Access, ObjectAttributes, Process, ClientId*, StartRoutine, StartContext) */
{
    u64 start = arg( 5 ), context = arg( 6 ), top, handle, ret = THREAD_RET_VA, cid[2];
    struct thread *t;
    int i, slot;

    for (i = 1; i < MAX_THREADS && threads[i].state != T_FREE; i++) ;
    for (slot = 0; slot < MAX_HANDLES && handles[slot].used; slot++) ;
    if (i == MAX_THREADS || slot == MAX_HANDLES) { regs.rax = 0xc000009a; return 0; }   /* STATUS_INSUFFICIENT_RESOURCES */
    t = &threads[i];
    memset( t, 0, sizeof(*t) );
    top = THREAD_STACKS + (i + 1) * 0x100000ull;
    map_new( top - STACK_SIZE, STACK_SIZE, PTE_P | PTE_W | PTE_NX );
    t->object = pool_alloc( 2 * PAGE );
    init_dispatcher_header( t->object, 6, 0, 0 );         /* thread object, not signalled until it ends */
    t->id = 8 + i * 4;
    t->priority = 8;
    t->xsave = initial_xsave;
    t->regs.rflags = 0x2;
    t->regs.rip = start;
    t->regs.rcx = context;
    t->regs.rsp = top - 0x1000 - 8;
    gwrite( t->regs.rsp, &ret, 8 );
    t->state = T_READY;

    handles[slot].used = 1;
    handles[slot].kind = 1;
    handles[slot].object = t->object;
    handle = HANDLE_BASE + slot * 4;
    gwrite( arg( 0 ), &handle, 8 );
    cid[0] = 4; cid[1] = t->id;
    if (arg( 4 )) gwrite( arg( 4 ), cid, 16 );
    out( "  thread %u created, start routine %s\n", t->id, where( start ) );
    regs.rax = 0;
    return 0;
}

static int impl_PsTerminateSystemThread(void) { return 2; }

/* (Routine, Context): run the routine on every processor at IPI_LEVEL and return its
 * result. There is one processor, so the routine is called once, in place of the stub's
 * return: its own return goes through a stub that restores the IRQL and the caller. */
static int impl_KeIpiGenericCall(void)
{
    struct thread *t = &threads[cur_thread];
    u64 ret = IPI_RET_VA;

    if (t->ipi_return) return -1;
    t->ipi_return = gread64( regs.rsp );
    t->ipi_irql = irql;
    irql = 29;                          /* IPI_LEVEL */
    gwrite( regs.rsp, &ret, 8 );
    regs.rip = arg( 0 );
    regs.rcx = arg( 1 );
    return 0;
}

/* (Thread, Priority) -> previous priority. Recorded only: the scheduler is round-robin. */
static int impl_KeSetActualBasePriorityThread(void)
{
    int i;
    for (i = 0; i < MAX_THREADS; i++)
    {
        if (threads[i].state == T_FREE || threads[i].object != arg( 0 )) continue;
        regs.rax = (u32)threads[i].priority;
        threads[i].priority = (int32_t)arg( 1 );
        return 0;
    }
    return -1;
}

static int impl_KeWaitForSingleObject(void)   /* (Object, Reason, Mode, Alertable, Timeout*) */
{
    u64 obj = arg( 0 );
    return begin_wait( &obj, 1, 1, arg( 4 ) );
}

static int impl_KeWaitForMultipleObjects(void)   /* (Count, Objects[], WaitType, Reason, Mode, Alertable, Timeout*, Blocks) */
{
    u64 objs[8];
    u32 count = arg( 0 );
    if (!count || count > 8 || gread( arg( 1 ), objs, count * 8 )) return -1;
    return begin_wait( objs, count, (u32)arg( 2 ) == 1, arg( 6 ) );
}

static int impl_KeDelayExecutionThread(void)   /* (Mode, Alertable, Interval*) */
{
    return arg( 2 ) ? begin_wait( NULL, 0, 0, arg( 2 ) ) : -1;
}

static int impl_KeSetEvent(void)
{
    int32_t one = 1;
    regs.rax = signal_state( arg( 0 ) );
    gwrite( arg( 0 ) + 4, &one, 4 );
    return 0;
}

static int impl_KeClearEvent(void)
{
    int32_t zero = 0;
    gwrite( arg( 0 ) + 4, &zero, 4 );
    regs.rax = 0;
    return 0;
}

static int impl_KeReleaseMutex(void)
{
    int32_t v = signal_state( arg( 0 ) ) + 1;
    u64 owner = 0;
    regs.rax = 0;
    gwrite( arg( 0 ) + 4, &v, 4 );
    if (v > 0) gwrite( arg( 0 ) + 0x28, &owner, 8 );
    return 0;
}

/* Objects here are never freed, so reference counts are not kept. */
static int impl_reference_noop(void) { regs.rax = 0; return 0; }

static int impl_ObReferenceObjectByHandle(void)   /* (Handle, Access, Type, Mode, Object*, Info) */
{
    int slot = handle_slot( arg( 0 ) );
    if (slot >= 0 && handles[slot].kind != 1) return -1;   /* file objects are not modelled */
    if (slot < 0) { regs.rax = 0xc0000008; return 0; }
    gwrite( arg( 4 ), &handles[slot].object, 8 );
    regs.rax = 0;
    return 0;
}

static int impl_MmGetSystemRoutineAddress(void)   /* (UNICODE_STRING *name) */
{
    u64 us = arg( 0 ), buffer;
    u16 bytes = 0, c;
    char name[64];
    unsigned int i;

    regs.rax = 0;
    if (!us || gread( us, &bytes, 2 ) || bytes / 2u >= sizeof(name)) return 0;
    buffer = gread64( us + 8 );
    for (i = 0; i < bytes / 2u; i++) { if (gread( buffer + i * 2, &c, 2 ) || c >= 0x80) return 0; name[i] = c; }
    name[i] = 0;
    for (i = 0; i < import_count; i++)   /* ntoskrnl.exe and the HAL are searched */
        if (!strcmp( imports[i].name, name ) && (!strcmp( imports[i].dll, "ntoskrnl.exe" ) || !strcmp( imports[i].dll, "hal.dll" )))
        { regs.rax = imports[i].va; break; }
    /* a name missing from the list is reported: on Windows it may well exist */
    out( "  system routine %s -> %s\n", name, regs.rax ? "found" : "NOT IN THE EXPORT LIST (NULL)" );
    return 0;
}

/* ---- system information: the modules that are really loaded in the guest ---- */

static char driver_module_path[256];

static void fill_module( u8 *m, unsigned int index )   /* RTL_PROCESS_MODULE_INFORMATION, 0x128 bytes */
{
    const char *path = index < module_count ? modules[index].path : driver_module_path;
    u64 base = index < module_count ? modules[index].base : image_base;
    u32 size = index < module_count ? modules[index].size : image_size;
    u16 v;

    memset( m, 0, 0x128 );
    memcpy( m + 0x10, &base, 8 );
    memcpy( m + 0x18, &size, 4 );
    v = index;                              memcpy( m + 0x20, &v, 2 );   /* LoadOrderIndex */
    v = 1;                                  memcpy( m + 0x24, &v, 2 );   /* LoadCount */
    v = strrchr( path, '\\' ) - path + 1;   memcpy( m + 0x26, &v, 2 );   /* OffsetToFileName */
    snprintf( (char *)m + 0x28, 256, "%s", path );
}

static int impl_ZwQuerySystemInformation(void)   /* (Class, Buffer, Length, ReturnLength*) */
{
    static u8 buf[(MAX_MODULES + 1) * 0x140 + 8];
    u32 class = arg( 0 ), size = arg( 2 ), len, i, count = module_count + 1;   /* the synthetic modules, then the driver */

    memset( buf, 0, sizeof(buf) );
    if (class == 11)        /* SystemModuleInformation: count, then the modules */
    {
        len = 8 + count * 0x128;
        memcpy( buf, &count, 4 );
        for (i = 0; i < count; i++) fill_module( buf + 8 + i * 0x128, i );
    }
    else if (class == 77)   /* SystemModuleInformationEx: entries chained by NextOffset, ended by a zero */
    {
        len = count * 0x140 + 2;
        for (i = 0; i < count; i++)
        {
            u16 next = 0x140;
            memcpy( buf + i * 0x140, &next, 2 );
            fill_module( buf + i * 0x140 + 8, i );
            memcpy( buf + i * 0x140 + 0x138, buf + i * 0x140 + 8 + 0x10, 8 );   /* DefaultBase */
        }
    }
    else
    {
        out( "  system information class %u is not implemented\n", class );
        return -1;
    }
    if (arg( 3 )) gwrite( arg( 3 ), &len, 4 );
    if (size < len) { pending_info_len = len; regs.rax = 0xc0000004; return 0; }   /* STATUS_INFO_LENGTH_MISMATCH */
    if (gwrite( arg( 1 ), buf, len )) { regs.rax = 0xc0000005; return 0; }
    regs.rax = 0;
    return 0;
}

/* stack probe: the whole stack is committed, and no register may change */
static int impl_chkstk(void) { return 0; }

static const struct { const char *name; impl_fn fn; } impls[] =
{
    { "DbgPrint",                       impl_DbgPrint },
    { "DbgPrintEx",                     impl_DbgPrintEx },
    { "ExAllocatePoolWithTag",          impl_ExAllocatePoolWithTag },
    { "ExAllocatePool",                 impl_ExAllocatePool },
    { "ExFreePoolWithTag",              impl_ExFreePoolWithTag },
    { "KeQueryActiveProcessorCountEx",  impl_KeQueryActiveProcessorCountEx },
    { "KeGetCurrentIrql",               impl_KeGetCurrentIrql },
    { "ExAllocateCacheAwareRundownProtection",       impl_ExAllocateCacheAwareRundownProtection },
    { "ExFreeCacheAwareRundownProtection",           impl_ExFreeCacheAwareRundownProtection },
    { "ExAcquireRundownProtection",                  impl_ExAcquireRundownProtection },
    { "ExAcquireRundownProtectionCacheAwareEx",      impl_ExAcquireRundownProtectionCacheAwareEx },
    { "ExReleaseRundownProtection",                  impl_ExReleaseRundownProtection },
    { "ExReleaseRundownProtectionCacheAwareEx",      impl_ExReleaseRundownProtectionCacheAwareEx },
    { "ExWaitForRundownProtectionRelease",           impl_ExWaitForRundownProtectionRelease },
    { "ExWaitForRundownProtectionReleaseCacheAware", impl_ExWaitForRundownProtectionRelease },
    { "KfRaiseIrql",                    impl_KfRaiseIrql },
    { "KeLowerIrql",                    impl_KeLowerIrql },
    { "KeAcquireSpinLockRaiseToDpc",    impl_KeAcquireSpinLockRaiseToDpc },
    { "KeReleaseSpinLock",              impl_KeReleaseSpinLock },
    { "KeAcquireSpinLockAtDpcLevel",    impl_KeAcquireSpinLockAtDpcLevel },
    { "KeReleaseSpinLockFromDpcLevel",  impl_KeReleaseSpinLockFromDpcLevel },
    { "ExAcquirePushLockExclusiveEx",   impl_ExAcquirePushLockExclusiveEx },
    { "ExReleasePushLockExclusiveEx",   impl_ExReleasePushLockExclusiveEx },
    { "KeEnterCriticalRegion",          impl_KeEnterCriticalRegion },
    { "KeLeaveCriticalRegion",          impl_KeLeaveCriticalRegion },
    { "KeAreAllApcsDisabled",           impl_KeAreAllApcsDisabled },
    { "KeInitializeGuardedMutex",       impl_KeInitializeGuardedMutex },
    { "KeAcquireGuardedMutex",          impl_KeAcquireGuardedMutex },
    { "KeReleaseGuardedMutex",          impl_KeReleaseGuardedMutex },
    { "KeInitializeMutex",              impl_KeInitializeMutex },
    { "KeInitializeTimer",              impl_KeInitializeTimer },
    { "KeInitializeTimerEx",            impl_KeInitializeTimerEx },
    { "KeInitializeDpc",                impl_KeInitializeDpc },
    { "ZwQuerySystemInformation",       impl_ZwQuerySystemInformation },
    { "MmGetSystemRoutineAddress",      impl_MmGetSystemRoutineAddress },
    { "PsCreateSystemThread",           impl_PsCreateSystemThread },
    { "PsTerminateSystemThread",        impl_PsTerminateSystemThread },
    { "KeIpiGenericCall",               impl_KeIpiGenericCall },
    { "KeSetActualBasePriorityThread",  impl_KeSetActualBasePriorityThread },
    { "KeWaitForSingleObject",          impl_KeWaitForSingleObject },
    { "KeWaitForMultipleObjects",       impl_KeWaitForMultipleObjects },
    { "KeDelayExecutionThread",         impl_KeDelayExecutionThread },
    { "KeSetEvent",                     impl_KeSetEvent },
    { "KeClearEvent",                   impl_KeClearEvent },
    { "KeReleaseMutex",                 impl_KeReleaseMutex },
    { "ObReferenceObjectByHandle",      impl_ObReferenceObjectByHandle },
    { "ObReferenceObjectByPointer",     impl_reference_noop },
    { "ObfReferenceObject",             impl_reference_noop },
    { "ObfDereferenceObject",           impl_reference_noop },
    { "IoAllocateMdl",                  impl_IoAllocateMdl },
    { "IoFreeMdl",                      impl_IoFreeMdl },
    { "MmBuildMdlForNonPagedPool",      impl_MmBuildMdlForNonPagedPool },
    { "MmMapLockedPagesSpecifyCache",   impl_MmMapLockedPagesSpecifyCache },
    { "KeSetTimer",                     impl_KeSetTimer },
    { "KeSetTimerEx",                   impl_KeSetTimerEx },
    { "KeCancelTimer",                  impl_KeCancelTimer },
    { "KeRegisterBugCheckReasonCallback",   impl_KeRegisterBugCheckReasonCallback },
    { "KeDeregisterBugCheckReasonCallback", impl_KeDeregisterBugCheckReasonCallback },
    { "KeGetCurrentProcessorNumberEx",  impl_KeGetCurrentProcessorNumberEx },
    { "RtlInitUnicodeString",           impl_RtlInitUnicodeString },
    { "RtlPcToFileHeader",              impl_RtlPcToFileHeader },
    { "RtlDuplicateUnicodeString",      impl_RtlDuplicateUnicodeString },
    { "RtlFreeUnicodeString",           impl_RtlFreeUnicodeString },
    { "RtlCompareMemory",               impl_RtlCompareMemory },
    { "RtlTimeToTimeFields",            impl_RtlTimeToTimeFields },
    { "ExSystemTimeToLocalTime",        impl_ExSystemTimeToLocalTime },
    { "KeQuerySystemTimePrecise",       impl_KeQuerySystemTimePrecise },
    { "KeQueryPerformanceCounter",      impl_KeQueryPerformanceCounter },
    { "KeInitializeEvent",              impl_KeInitializeEvent },
    { "KeInitializeSpinLock",           impl_zero_pointer },
    { "ExInitializePushLock",           impl_zero_pointer },
    { "ExInitializeRundownProtection",  impl_zero_pointer },
    { "PsGetCurrentProcessId",          impl_PsGetCurrentProcessId },
    { "PsGetCurrentThreadId",           impl_PsGetCurrentThreadId },
    { "IoGetCurrentProcess",            impl_IoGetCurrentProcess },
    { "ExGetPreviousMode",              impl_ExGetPreviousMode },
    { "swprintf_s",                     impl_swprintf_s },
    { "_snprintf_s",                    impl_snprintf_s },
    { "_vsnwprintf",                    impl_vsnwprintf },
    { "IoCreateFileEx",                 impl_IoCreateFileEx },
    { "ZwWriteFile",                    impl_ZwWriteFile },
    { "ZwReadFile",                     impl_ZwReadFile },
    { "ZwFlushBuffersFile",             impl_ZwFlushBuffersFile },
    { "ZwClose",                        impl_ZwClose },
    { "strcmp",                         impl_strcmp },
    { "strchr",                         impl_strchr },
    { "strnlen",                        impl_strnlen },
    { "strcpy_s",                       impl_strcpy_s },
    { "strncpy_s",                      impl_strncpy_s },
    { "wcscpy_s",                       impl_wcscpy_s },
    { "wcscat_s",                       impl_wcscat_s },
    { "strlen",                         impl_strlen },
    { "wcslen",                         impl_wcslen },
    { "__chkstk",                       impl_chkstk },
};

/* ---- virtual machine ---------------------------------------------------- */

static void set_segment( struct kvm_segment *seg, u16 selector, int code )
{
    memset( seg, 0, sizeof(*seg) );
    seg->selector = selector;
    seg->limit = 0xffffffff;
    seg->type = code ? 0xb : 0x3;
    seg->present = 1;
    seg->s = 1;
    seg->g = 1;
    if (code) seg->l = 1; else seg->db = 1;
}

static void setup_cpu( int kvm )
{
    struct kvm_sregs sregs;
    struct kvm_cpuid2 *cpuid;
    struct kvm_xcrs xcrs;
    u64 *gdt, *idt, tss_desc[2];
    unsigned int i, have_xsave = 0, have_avx = 0;

    /* processor identification: exactly what KVM reports for this host, unedited */
    cpuid = calloc( 1, sizeof(*cpuid) + 256 * sizeof(struct kvm_cpuid_entry2) );
    cpuid->nent = 256;
    if (ioctl( kvm, KVM_GET_SUPPORTED_CPUID, cpuid ) < 0) die( "KVM_GET_SUPPORTED_CPUID: %s", strerror(errno) );
    for (i = 0; i < cpuid->nent; i++)
    {
        if (cpuid->entries[i].function == 1)
        {
            have_xsave = (cpuid->entries[i].ecx >> 26) & 1;
            have_avx = (cpuid->entries[i].ecx >> 28) & 1;
            out( "cpuid: leaf 1 ecx=%08x (hypervisor bit %u), as reported by KVM\n",
                 cpuid->entries[i].ecx, cpuid->entries[i].ecx >> 31 );
        }
    }
    if (ioctl( vcpu, KVM_SET_CPUID2, cpuid ) < 0) die( "KVM_SET_CPUID2: %s", strerror(errno) );
    free( cpuid );

    gdt = map_new( GDT_VA, PAGE, PTE_P | PTE_W | PTE_NX );
    gdt[2] = 0x00209b0000000000ull;   /* 0x10 kernel code, 64-bit */
    gdt[3] = 0x00cf93000000ffffull;   /* 0x18 kernel data */
    gdt[4] = 0x00cffb000000ffffull;   /* 0x20 user code, 32-bit */
    gdt[5] = 0x00cff3000000ffffull;   /* 0x28 user data */
    gdt[6] = 0x0020fb0000000000ull;   /* 0x30 user code, 64-bit */
    map_new( TSS_VA, PAGE, PTE_P | PTE_W | PTE_NX );
    tss_desc[0] = 0x0000890000000067ull | ((TSS_VA & 0xffffff) << 16) | ((TSS_VA >> 24 & 0xff) << 56);
    tss_desc[1] = TSS_VA >> 32;
    gdt[8] = tss_desc[0];             /* 0x40 task state segment */
    gdt[9] = tss_desc[1];

    /* every exception vector exits to the host, which reports it and stops */
    idt = map_new( IDT_VA, PAGE, PTE_P | PTE_W | PTE_NX );
    {
        u8 *stubs = map_new( EXC_VA, PAGE, PTE_P );
        for (i = 0; i < 256; i++)
        {
            u64 handler = EXC_VA + i * 8;
            stubs[i * 8] = 0xe6; stubs[i * 8 + 1] = PORT_EXC; stubs[i * 8 + 2] = 0xf4;
            idt[i * 2] = (handler & 0xffff) | (0x10ull << 16) | (0x8e00ull << 32) | ((handler >> 16 & 0xffff) << 48);
            idt[i * 2 + 1] = handler >> 32;
        }
    }
    {
        u8 *ret = map_new( RET_VA, PAGE, PTE_P );
        ret[0] = 0xe6; ret[1] = PORT_RETURN; ret[2] = 0xf4;
        ret[8] = 0xe6; ret[9] = PORT_THREAD; ret[10] = 0xf4;
        ret[16] = 0xe6; ret[17] = PORT_IPI; ret[18] = 0xf4;
    }

    if (ioctl( vcpu, KVM_GET_SREGS, &sregs ) < 0) die( "KVM_GET_SREGS: %s", strerror(errno) );
    sregs.cr3 = pml4;
    sregs.cr0 = 0x80050033;                        /* PG WP NE ET MP PE */
    sregs.cr4 = 0x20 | 0x200 | 0x400;              /* PAE OSFXSR OSXMMEXCPT */
    if (have_xsave) sregs.cr4 |= 0x40000;          /* OSXSAVE */
    sregs.efer = 0x1 | 0x100 | 0x400 | 0x800;      /* SCE LME LMA NXE */
    set_segment( &sregs.cs, 0x10, 1 );
    set_segment( &sregs.ss, 0x18, 0 );
    set_segment( &sregs.ds, 0x2b, 0 ); sregs.ds.dpl = 3;
    set_segment( &sregs.es, 0x2b, 0 ); sregs.es.dpl = 3;
    set_segment( &sregs.fs, 0x53, 0 ); sregs.fs.dpl = 3;
    set_segment( &sregs.gs, 0x2b, 0 ); sregs.gs.dpl = 3;
    sregs.gs.base = KPCR_VA;
    memset( &sregs.tr, 0, sizeof(sregs.tr) );
    sregs.tr.selector = 0x40; sregs.tr.base = TSS_VA; sregs.tr.limit = 0x67; sregs.tr.type = 0xb; sregs.tr.present = 1;
    memset( &sregs.ldt, 0, sizeof(sregs.ldt) );
    sregs.ldt.unusable = 1;
    sregs.gdt.base = GDT_VA; sregs.gdt.limit = 0x4f;
    sregs.idt.base = IDT_VA; sregs.idt.limit = 0xfff;
    if (ioctl( vcpu, KVM_SET_SREGS, &sregs ) < 0) die( "KVM_SET_SREGS: %s", strerror(errno) );

    if (have_xsave)
    {
        memset( &xcrs, 0, sizeof(xcrs) );
        xcrs.nr_xcrs = 1;
        xcrs.xcrs[0].xcr = 0;
        xcrs.xcrs[0].value = have_avx ? 7 : 3;
        if (ioctl( vcpu, KVM_SET_XCRS, &xcrs ) < 0) out( "note: KVM_SET_XCRS failed: %s\n", strerror(errno) );
    }
}

static int lock_mode;
static u64 lock_target;

static void setup_kernel_objects( u64 *driver_object, u64 *registry_path, const char *service )
{
    u8 *kpcr = kpcr_mem = map_obj( KPCR_VA, 2 * PAGE, PTE_P | PTE_W | PTE_NX, "ProcessorControlRegion" );
    u64 thread = pool_obj( 2 * PAGE, "CurrentThread" ), process = pool_obj( 2 * PAGE, "CurrentProcess" );
    u64 object = pool_obj( PAGE, "DriverObject" ), section = pool_obj( PAGE, "DriverSection" );
    u64 path = pool_obj( PAGE, "RegistryPath" );
    u64 self = KPCR_VA, prcb = KPCR_VA + 0x180, v;
    u16 name[128], key[256];
    unsigned int i, n;
    u8 *p;

    /* processor control region: gs:[0x18] is the region, gs:[0x20] the processor block,
     * gs:[0x188] the current thread */
    v = GDT_VA;               memcpy( kpcr + 0x00, &v, 8 );   /* GdtBase */
    v = TSS_VA;               memcpy( kpcr + 0x08, &v, 8 );   /* TssBase */
    memcpy( kpcr + 0x18, &self, 8 );                          /* Self */
    memcpy( kpcr + 0x20, &prcb, 8 );                          /* CurrentPrcb */
    /* queued spin locks: each entry is { Next, Lock }, and Lock points at a lock in the
     * kernel image's data. ASSUMPTION, no Windows reference: which entries are populated. */
    v = pool_obj( PAGE, "LockArray" );
                              memcpy( kpcr + 0x28, &v, 8 );   /* LockArray */
    p = gva( v );
    for (i = 0; i < 16; i++)
    {
        v = DATA_VA + DATA_SIZE - 0x100 + i * 8;
        if (lock_mode == 1) v = 0;                                          /* experiment: empty entries */
        if (lock_mode == 2) v = i ? 0 : pool_obj( PAGE, "LockTarget" );     /* experiment: outside any image */
        if (lock_mode == 2) { if (!i) lock_target = v; v = lock_target + i * 8; }
        memcpy( p + i * 16 + 8, &v, 8 );
    }
    memcpy( kpcr + 0x30, &self, 8 );                          /* Used_Self */
    v = IDT_VA;               memcpy( kpcr + 0x38, &v, 8 );   /* IdtBase */
    memcpy( kpcr + 0x180 + 0x8, &thread, 8 );
    current_process = process;
    current_thread = thread;
    init_dispatcher_header( thread, 6, 0, 0 );
    threads[0].state = T_READY;
    threads[0].object = thread;
    threads[0].id = 8;
    threads[0].priority = 8;

    for (n = 0; service[n] && n < 100; n++) name[n] = service[n];
    name[n] = 0;

    /* \Registry\Machine\System\CurrentControlSet\Services\<service> */
    {
        static const char prefix[] = "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\";
        unsigned int k = 0;
        for (i = 0; prefix[i]; i++) key[k++] = prefix[i];
        for (i = 0; i < n; i++) key[k++] = name[i];
        key[k] = 0;
        p = gva( path );
        v = k * 2;            memcpy( p, &v, 2 );          /* Length */
        v = k * 2 + 2;        memcpy( p + 2, &v, 2 );      /* MaximumLength */
        v = path + 0x10;      memcpy( p + 8, &v, 8 );      /* Buffer */
        memcpy( p + 0x10, key, k * 2 + 2 );
    }

    /* loader entry behind DriverSection */
    p = gva( section );
    v = section;              memcpy( p, &v, 8 ); memcpy( p + 8, &v, 8 );   /* InLoadOrderLinks, self-linked */
    v = image_base;           memcpy( p + 0x30, &v, 8 );   /* DllBase */
    v = entry_point;          memcpy( p + 0x38, &v, 8 );   /* EntryPoint */
    v = image_size;           memcpy( p + 0x40, &v, 4 );   /* SizeOfImage */

    /* DRIVER_OBJECT */
    p = gva( object );
    v = 4;                    memcpy( p, &v, 2 );          /* Type: IO_TYPE_DRIVER */
    v = 0x150;                memcpy( p + 2, &v, 2 );      /* Size */
    v = image_base;           memcpy( p + 0x18, &v, 8 );   /* DriverStart */
    v = image_size;           memcpy( p + 0x20, &v, 4 );   /* DriverSize */
    v = section;              memcpy( p + 0x28, &v, 8 );   /* DriverSection */
    v = object + 0x150;       memcpy( p + 0x30, &v, 8 );   /* DriverExtension */
    v = entry_point;          memcpy( p + 0x58, &v, 8 );   /* DriverInit */
    v = import_address( "ntoskrnl.exe", "IopInvalidDeviceRequest", 0 );
    for (i = 0; i < 28; i++)  memcpy( p + 0x70 + i * 8, &v, 8 );            /* MajorFunction */
    v = object;               memcpy( p + 0x150, &v, 8 );  /* DRIVER_EXTENSION.DriverObject */

    *driver_object = object;
    *registry_path = path;
}

static void dump_regs( const char *title )
{
    struct kvm_sregs sregs;

    ioctl( vcpu, KVM_GET_REGS, &regs );
    ioctl( vcpu, KVM_GET_SREGS, &sregs );
    out( "%s\n", title );
    out( "  rip=%s rsp=%016llx rflags=%08llx cs=%04x ss=%04x cr2=%016llx\n", where( regs.rip ), regs.rsp,
         regs.rflags, sregs.cs.selector, sregs.ss.selector, sregs.cr2 );
    out( "  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n", regs.rax, regs.rbx, regs.rcx, regs.rdx );
    out( "  rsi=%016llx rdi=%016llx rbp=%016llx  r8=%016llx\n", regs.rsi, regs.rdi, regs.rbp, regs.r8 );
    out( "   r9=%016llx r10=%016llx r11=%016llx r12=%016llx\n", regs.r9, regs.r10, regs.r11, regs.r12 );
    out( "  r13=%016llx r14=%016llx r15=%016llx\n", regs.r13, regs.r14, regs.r15 );
}

/* with -w, model-specific register accesses by the guest exit to the host */
static void setup_msr_watch( int vm )
{
    static u8 deny[4][0x2000 / 8];   /* a clear bit denies the access, which then exits */
    static const struct { u32 base, count; } ranges[4] =
    {
        { 0x00000000, 0x800 }, { 0x00000900, 0x1700 },   /* the x2APIC range cannot be filtered */
        { 0x40000000, 0x1000 },                          /* hypervisor synthetic registers */
        { 0xc0000000, 0x2000 },
    };
    struct kvm_enable_cap cap;
    struct kvm_msr_filter filter;
    unsigned int i;

    memset( &cap, 0, sizeof(cap) );
    cap.cap = KVM_CAP_X86_USER_SPACE_MSR;
    cap.args[0] = KVM_MSR_EXIT_REASON_FILTER;
    if (ioctl( vm, KVM_ENABLE_CAP, &cap ) < 0) { out( "note: MSR accesses are not logged: %s\n", strerror(errno) ); return; }
    memset( &filter, 0, sizeof(filter) );
    filter.flags = KVM_MSR_FILTER_DEFAULT_ALLOW;
    for (i = 0; i < 4; i++)
    {
        filter.ranges[i].flags = KVM_MSR_FILTER_READ | KVM_MSR_FILTER_WRITE;
        filter.ranges[i].base = ranges[i].base;
        filter.ranges[i].nmsrs = ranges[i].count;
        filter.ranges[i].bitmap = deny[i];
    }
    if (ioctl( vm, KVM_X86_SET_MSR_FILTER, &filter ) < 0) out( "note: MSR accesses are not logged: %s\n", strerror(errno) );
}

static unsigned int watch_lines;

static void watch_line( const char *fmt, ... )
{
    va_list ap;

    if (++watch_lines > 4000) return;
    va_start( ap, fmt );
    vprintf( fmt, ap );
    va_end( ap );
    if (watch_lines == 4000) printf( "watch: further accesses are counted but not listed\n" );
    fflush( stdout );
}

/* returns 0 when the access was to a watched structure */
static int handle_watch_access(void)
{
    u64 pa = run->mmio.phys_addr, value = 0;
    unsigned int i, len = run->mmio.len;

    for (i = 0; i < watch_count; i++)
    {
        if (pa - watches[i].pa >= watches[i].size) continue;
        ioctl( vcpu, KVM_GET_REGS, &regs );
        if (run->mmio.is_write)
        {
            memcpy( watch_mem + (pa - WATCH_PA), run->mmio.data, len );
            watches[i].writes++;
        }
        else
        {
            memcpy( run->mmio.data, watch_mem + (pa - WATCH_PA), len );
            watches[i].reads++;
        }
        memcpy( &value, run->mmio.data, len > 8 ? 8 : len );
        if (!strcmp( watches[i].name, "KernelExportAddresses" ) && (pa - watches[i].pa) / 4 < modules[0].count)
            watch_line( "watch: %s export address of %s from %s\n", run->mmio.is_write ? "write" : "read",
                        imports[modules[0].order[(pa - watches[i].pa) / 4]].name, where( regs.rip ) );
        else
            watch_line( "watch: %s %u bytes at %s+%#" PRIx64 " (value %#" PRIx64 ") from %s\n",
                        run->mmio.is_write ? "write" : "read", len, watches[i].name, pa - watches[i].pa, value,
                        where( regs.rip ) );
        return 0;
    }
    return -1;
}

static void handle_msr_access( int write )
{
    struct { struct kvm_msrs hdr; struct kvm_msr_entry entry; } msrs;

    ioctl( vcpu, KVM_GET_REGS, &regs );
    memset( &msrs, 0, sizeof(msrs) );
    msrs.hdr.nmsrs = 1;
    msrs.entry.index = run->msr.index;
    if (write)
    {
        msrs.entry.data = run->msr.data;
        run->msr.error = ioctl( vcpu, KVM_SET_MSRS, &msrs ) != 1;
        watch_line( "watch: wrmsr %#x value %#llx from %s%s\n", run->msr.index, run->msr.data, where( regs.rip ),
                    run->msr.error ? " (rejected, #GP)" : "" );
    }
    else
    {
        run->msr.error = ioctl( vcpu, KVM_GET_MSRS, &msrs ) != 1;
        run->msr.data = msrs.entry.data;
        watch_line( "watch: rdmsr %#x (value %#llx) from %s%s\n", run->msr.index, run->msr.data, where( regs.rip ),
                    run->msr.error ? " (not available, #GP)" : "" );
    }
}

static void on_alarm( int sig ) { (void)sig; }

static void summary(void)
{
    unsigned int i, called = 0;

    for (i = 0; i < watch_count; i++)
        if (watches[i].reads || watches[i].writes)
            out( "watched %s: %u reads, %u writes\n", watches[i].name, watches[i].reads, watches[i].writes );
    if (watch_enabled && !watch_lines) out( "watched structures and registers: no access\n" );
    for (i = 0; i < import_count; i++) if (imports[i].calls) called++;
    out( "kernel functions called: %u of %u known names\n", called, import_count );
    for (i = 0; i < import_count; i++)
        if (imports[i].calls) out( "  %6u  %s\n", imports[i].calls, imports[i].name );
}

int main( int argc, char **argv )
{
    static const char * const exc_names[32] =
    {
        "#DE divide error", "#DB debug", "NMI", "#BP breakpoint", "#OF overflow", "#BR bound", "#UD invalid opcode",
        "#NM device not available", "#DF double fault", "9", "#TS invalid TSS", "#NP segment not present",
        "#SS stack fault", "#GP general protection", "#PF page fault", "15", "#MF x87", "#AC alignment check",
        "#MC machine check", "#XM SIMD", "#VE", "#CP control protection",
    };
    struct kvm_userspace_memory_region region;
    struct sigaction sa;
    struct itimerval timer;
    const char *path = NULL, *service = "driver", *exports_path = "ntoskrnl.exe.exports", *extra_modules[4];
    int extra_count = 0;
    u64 driver_object, registry_path, calls = 0, ticks = 0, limit_ms = 10000, max_calls = 5000000;
    int kvm, vm, i, r;

    for (i = 1; i < argc; i++)
    {
        if (!strcmp( argv[i], "-q" )) verbose = 0;
        else if (!strcmp( argv[i], "-v" )) verbose = 2;
        else if (!strcmp( argv[i], "-w" )) watch_enabled = 1;
        else if (!strcmp( argv[i], "-n" ) && i + 1 < argc) service = argv[++i];
        else if (!strcmp( argv[i], "-l" ) && i + 1 < argc) lock_mode = atoi( argv[++i] );
        else if (!strcmp( argv[i], "-r" ) && i + 1 < argc) sandbox_root = argv[++i];
        else if (!strcmp( argv[i], "-M" ) && i + 1 < argc) { if (extra_count < 4) extra_modules[extra_count++] = argv[++i]; }
        else if (!strcmp( argv[i], "-e" ) && i + 1 < argc) exports_path = argv[++i];
        else if (!strcmp( argv[i], "-t" ) && i + 1 < argc) limit_ms = strtoull( argv[++i], NULL, 0 );
        else if (!path) path = argv[i];
    }
    if (!path)
    {
        fprintf( stderr, "usage: ntvm [-q|-v] [-w] [-l 0|1|2] [-e export-list] [-r sandbox-dir] [-M module-name] [-n service-name] [-t timeout-ms] driver.sys\n" );
        return 2;
    }

    if ((kvm = open( "/dev/kvm", O_RDWR | O_CLOEXEC )) < 0) die( "/dev/kvm: %s", strerror(errno) );
    if ((vm = ioctl( kvm, KVM_CREATE_VM, 0 )) < 0) die( "KVM_CREATE_VM: %s", strerror(errno) );
    ram = mmap( NULL, GUEST_RAM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0 );
    if (ram == MAP_FAILED) die( "cannot allocate guest memory" );
    memset( &region, 0, sizeof(region) );
    region.memory_size = GUEST_RAM;
    region.userspace_addr = (u64)ram;
    if (ioctl( vm, KVM_SET_USER_MEMORY_REGION, &region ) < 0) die( "KVM_SET_USER_MEMORY_REGION: %s", strerror(errno) );
    if ((vcpu = ioctl( vm, KVM_CREATE_VCPU, 0 )) < 0) die( "KVM_CREATE_VCPU: %s", strerror(errno) );
    run = mmap( NULL, ioctl( kvm, KVM_GET_VCPU_MMAP_SIZE, 0 ), PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0 );
    if (run == MAP_FAILED) die( "cannot map the vcpu state" );

    if (watch_enabled)
    {
        watch_mem = mmap( NULL, WATCH_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
        if (watch_mem == MAP_FAILED) die( "cannot allocate the watch area" );
        setup_msr_watch( vm );
    }
    pml4 = palloc( PAGE );
    get_module( "ntoskrnl.exe" );
    map_new( STACK_TOP - STACK_SIZE, STACK_SIZE, PTE_P | PTE_W | PTE_NX );
    kusd_init();
    load_export_names( exports_path, "ntoskrnl.exe" );
    load_export_names( "ntoskrnl.exe.extra.exports", "ntoskrnl.exe" );
    for (i = 0; i < extra_count; i++) get_module( extra_modules[i] );   /* experiment: one more loaded module */
    load_image( path );
    setup_kernel_objects( &driver_object, &registry_path, service );
    for (i = 0; i < (int)module_count; i++) build_module_exports( &modules[i] );
    setup_cpu( kvm );

    memset( &regs, 0, sizeof(regs) );
    regs.rflags = 0x2;                       /* interrupts disabled: there is no interrupt source */
    regs.rip = entry_point;
    regs.rcx = driver_object;
    regs.rdx = registry_path;
    regs.rsp = STACK_TOP - 0x1000 - 8;       /* as after a call: rsp + 8 is 16-byte aligned */
    {
        u64 ret = RET_VA;
        gwrite( regs.rsp, &ret, 8 );
    }
    if (ioctl( vcpu, KVM_SET_REGS, &regs ) < 0) die( "KVM_SET_REGS: %s", strerror(errno) );
    if (ioctl( vcpu, KVM_GET_XSAVE, &initial_xsave ) < 0) die( "KVM_GET_XSAVE: %s", strerror(errno) );
    snprintf( driver_module_path, sizeof(driver_module_path), "\\SystemRoot\\System32\\drivers\\%s.sys", service );
    run_limit_100ns = limit_ms * 10000ull;
    run_start_100ns = monotonic_100ns();

    out( "entry: DriverEntry(%#" PRIx64 ", %#" PRIx64 ") at ring 0, cs=0x10, gs base %#llx\n",
         driver_object, registry_path, KPCR_VA );

    /* a 1 ms timer keeps the shared tick count live and bounds the run */
    memset( &sa, 0, sizeof(sa) );
    sa.sa_handler = on_alarm;
    sa.sa_flags = SA_RESTART;                /* KVM_RUN still returns EINTR; ordinary writes are restarted */
    sigaction( SIGALRM, &sa, NULL );
    timer.it_interval.tv_sec = 0; timer.it_interval.tv_usec = 1000;
    timer.it_value = timer.it_interval;
    setitimer( ITIMER_REAL, &timer, NULL );
    clock_gettime( CLOCK_MONOTONIC, &start_time );

    for (;;)
    {
        kusd_update();
        if (ioctl( vcpu, KVM_RUN, 0 ) < 0)
        {
            if (errno != EINTR) die( "KVM_RUN: %s", strerror(errno) );
            if (timers_expire())
            {
                dump_regs( "result: STOPPED, a timer with a deferred procedure call is due: DPC delivery is not implemented" );
                summary();
                return 3;
            }
            if (++ticks >= limit_ms)
            {
                if (entry_returned) { out( "end: time limit reached with %d system threads alive\n", live_threads() ); summary(); return 0; }
                dump_regs( "result: TIMEOUT, the entry point did not return" );
                summary();
                return 4;
            }
            if (!(ticks % 10) && irql < 2 && other_thread_ready())
            {
                ioctl( vcpu, KVM_GET_REGS, &regs );
                if (!in_stub_area( regs.rip ))   /* not in the middle of an import call */
                {
                    threads[cur_thread].regs = regs;
                    if ((r = reschedule())) goto scheduler_stop;
                }
            }
            continue;
        }

        if (run->exit_reason == KVM_EXIT_MMIO && !handle_watch_access()) continue;
        if (run->exit_reason == KVM_EXIT_X86_RDMSR) { handle_msr_access( 0 ); continue; }
        if (run->exit_reason == KVM_EXIT_X86_WRMSR) { handle_msr_access( 1 ); continue; }

        if (run->exit_reason == KVM_EXIT_IO && run->io.direction == KVM_EXIT_IO_OUT)
        {
            ioctl( vcpu, KVM_GET_REGS, &regs );

            if (run->io.port == PORT_RETURN)
            {
                out( "result: DriverEntry returned %08x after %" PRIu64 " import calls\n", (u32)regs.rax, calls );
                threads[cur_thread].state = T_DONE;
                if ((int32_t)regs.rax < 0 || !live_threads()) { summary(); return (u32)regs.rax ? 1 : 0; }
                entry_returned = 1;
                out( "  %d system threads keep running until the time limit\n", live_threads() );
                if ((r = reschedule())) goto scheduler_stop;
                continue;
            }
            if (run->io.port == PORT_IPI)
            {
                struct thread *t = &threads[cur_thread];
                if (verbose) out( "  KeIpiGenericCall routine returned %#llx\n", regs.rax );
                irql = t->ipi_irql;
                regs.rip = t->ipi_return;
                t->ipi_return = 0;
                if (ioctl( vcpu, KVM_SET_REGS, &regs ) < 0) die( "KVM_SET_REGS: %s", strerror(errno) );
                continue;
            }
            if (run->io.port == PORT_THREAD)
            {
                int32_t one = 1;
                out( "  thread %u ended\n", threads[cur_thread].id );
                gwrite( threads[cur_thread].object + 4, &one, 4 );
                threads[cur_thread].state = T_DONE;
                if ((r = reschedule())) goto scheduler_stop;
                continue;
            }
            if (run->io.port == PORT_EXC)
            {
                unsigned int vector = (regs.rip - EXC_VA) / 8;   /* rip is at or just after the 2-byte out */
                int has_code = vector == 8 || (vector >= 10 && vector <= 14) || vector == 17 || vector == 21;
                u64 frame = regs.rsp + (has_code ? 8 : 0);
                char title[160];

                snprintf( title, sizeof(title), "result: EXCEPTION %u (%s) at %s, error code %#" PRIx64,
                          vector, vector < 32 && exc_names[vector] ? exc_names[vector] : "?",
                          where( gread64( frame ) ), has_code ? gread64( regs.rsp ) : 0 );
                dump_regs( title );
                out( "  interrupted: cs=%04x rflags=%08x rsp=%016" PRIx64 "\n", (u16)gread64( frame + 8 ),
                     (u32)gread64( frame + 16 ), gread64( frame + 24 ) );
                summary();
                return 5;
            }
            if (run->io.port == PORT_IMPORT)
            {
                unsigned int k;
                struct import *imp = stub_import( regs.rip );   /* rip is still at the 2-byte out */
                u64 ret = gread64( regs.rsp );
                impl_fn fn = NULL;

                if (!imp) die( "exit from an unknown stub at %#llx", regs.rip );
                imp->calls++;
                calls++;
                for (k = 0; k < sizeof(impls) / sizeof(impls[0]); k++)
                    if (!strcmp( impls[k].name, imp->name )) fn = impls[k].fn;
                if (verbose)
                    out( "call %s(%#llx, %#llx, %#llx, %#llx) from %s\n", imp->name, regs.rcx, regs.rdx, regs.r8,
                         regs.r9, where( ret ) );
                if (!strcmp( imp->name, "IoCreateFileEx" ) || !strcmp( imp->name, "ZwOpenKey" ) ||
                    !strcmp( imp->name, "ZwCreateKey" ) || !strcmp( imp->name, "ZwOpenDirectoryObject" ))
                {
                    /* OBJECT_ATTRIBUTES is the third argument: show the name being opened */
                    u64 us = gread64( arg( 2 ) + 0x10 );
                    u16 bytes = 0;
                    if (us) gread( us, &bytes, 2 );
                    out( "  object name: %s\n", us ? gstr( gread64( us + 8 ), 1, bytes / 2 ) : "(none)" );
                }
                if (verbose && !strcmp( imp->name, "strcmp" ))
                    out( "  strcmp(\"%s\", \"%s\")\n", gstr( arg( 0 ), 0, 80 ), gstr( arg( 1 ), 0, 80 ) );
                r = fn ? fn() : -1;
                if (r < 0)
                {
                    out( "result: STOPPED at the first call that is not implemented: %s!%s, called from %s "
                         "after %" PRIu64 " import calls (thread %u)\n", imp->dll, imp->name, where( ret ), calls - 1,
                         threads[cur_thread].id );
                    summary();
                    return 3;
                }
                if (r == 1 || r == 2)   /* the thread blocks in a wait, or ends */
                {
                    if (r == 2)
                    {
                        int32_t one = 1;
                        out( "  thread %u ended\n", threads[cur_thread].id );
                        gwrite( threads[cur_thread].object + 4, &one, 4 );
                        threads[cur_thread].state = T_DONE;
                    }
                    else
                    {
                        threads[cur_thread].regs = regs;
                        threads[cur_thread].regs.rip += 2;   /* resume at the stub's ret; the wait status goes in rax */
                        threads[cur_thread].state = T_WAITING;
                    }
                    if ((r = reschedule())) goto scheduler_stop;
                    continue;
                }
                if (calls > max_calls) { out( "result: STOPPED after %" PRIu64 " import calls\n", calls ); summary(); return 4; }
                if (ioctl( vcpu, KVM_SET_REGS, &regs ) < 0) die( "KVM_SET_REGS: %s", strerror(errno) );
                continue;
            }
            {
                char title[96];
                snprintf( title, sizeof(title), "result: STOPPED, the driver wrote to I/O port %#x", run->io.port );
                dump_regs( title );
                summary();
                return 6;
            }
        }

        {
            char title[128];
            snprintf( title, sizeof(title), "result: STOPPED, unexpected KVM exit %u%s", run->exit_reason,
                      run->exit_reason == KVM_EXIT_HLT ? " (hlt)" :
                      run->exit_reason == KVM_EXIT_SHUTDOWN ? " (triple fault)" :
                      run->exit_reason == KVM_EXIT_MMIO ? " (access outside guest memory)" :
                      run->exit_reason == KVM_EXIT_IO ? " (port input)" :
                      run->exit_reason == KVM_EXIT_INTERNAL_ERROR ? " (KVM could not emulate an instruction)" : "" );
            dump_regs( title );
            if (run->exit_reason == KVM_EXIT_MMIO) out( "  physical address %#llx\n", run->mmio.phys_addr );
            summary();
            return 6;
        }
        continue;

scheduler_stop:
        if (r == 2) out( "result: STOPPED, a timer with a deferred procedure call is due: DPC delivery is not implemented\n" );
        else if (entry_returned) out( "end: %s with %d system threads alive\n", r == 3 ? "time limit reached" : "no thread can run", live_threads() );
        else out( "result: %s\n", r == 3 ? "TIMEOUT, the entry point did not return" : "STOPPED, every thread is blocked and nothing can wake one" );
        summary();
        return entry_returned ? 0 : r == 2 ? 3 : 4;
    }
}
