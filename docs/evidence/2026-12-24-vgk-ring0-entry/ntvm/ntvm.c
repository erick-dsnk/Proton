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
static unsigned int import_count;
static u64 data_next = DATA_VA;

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

struct data_export { const char *name; unsigned int size; u64 value; int pointer_to_object; };

static struct data_export data_exports[] =
{
    { "KeNumberProcessors",     4, 1 },                    /* the guest has one processor */
    { "MmHighestUserAddress",   8, 0x00007ffffffeffffull },
    { "MmUserProbeAddress",     8, 0x00007fffffff0000ull },
    { "MmSystemRangeStart",     8, 0xffff800000000000ull },
    { "KdDebuggerEnabled",      1, 0 },
    { "KdDebuggerNotPresent",   1, 1 },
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

static u64 import_address( const char *dll, const char *name, int data_hint )
{
    struct import *imp;
    unsigned int i;

    for (i = 0; i < import_count; i++)
        if (!strcmp( imports[i].name, name ) && !strcasecmp( imports[i].dll, dll )) return imports[i].va;

    if (import_count == MAX_IMPORTS) die( "too many imports" );
    imp = &imports[import_count];
    snprintf( imp->name, sizeof(imp->name), "%s", name );
    snprintf( imp->dll, sizeof(imp->dll), "%s", dll );

    for (i = 0; i < sizeof(data_exports) / sizeof(data_exports[0]); i++)
    {
        const struct data_export *d = &data_exports[i];
        u64 value = d->value;

        if (strcmp( d->name, name )) continue;
        /* an opaque kernel object: the variable holds a pointer to a zeroed pool allocation */
        if (d->pointer_to_object) value = pool_obj( 0x400, d->name );
        imp->is_data = 1;
        imp->va = data_next;
        data_next += 16;
        if (data_next > DATA_VA + DATA_SIZE - 0x100 || gwrite( imp->va, &value, d->size )) die( "data export area exhausted" );
        import_count++;
        return imp->va;
    }

    if (data_hint)   /* a data export with no modelled value: zero */
    {
        imp->is_data = 1;
        imp->va = data_next;
        data_next += 16;
        if (data_next > DATA_VA + DATA_SIZE - 0x100) die( "data export area exhausted" );
        import_count++;
        return imp->va;
    }

    /* a function: "out %al, $PORT_IMPORT; ret". It clobbers no register. */
    imp->va = STUB_VA + import_count * 8;   /* the stub index is the index in imports[] */
    {
        static const u8 stub[8] = { 0xe6, PORT_IMPORT, 0xc3, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc };
        if (imp->va + 8 > STUB_VA + STUB_SIZE || gwrite( imp->va, stub, sizeof(stub) )) die( "stub area exhausted" );
    }
    import_count++;
    return imp->va;
}

/* ---- synthetic kernel image -------------------------------------------- */

static unsigned int export_order[MAX_IMPORTS];   /* export table index -> imports[] index */
static unsigned int export_count;

static int is_kernel_dll( const char *dll ) { return !strcasecmp( dll, "ntoskrnl.exe" ); }

static int compare_exports( const void *a, const void *b )
{
    return strcmp( imports[*(const unsigned int *)a].name, imports[*(const unsigned int *)b].name );
}

/* every name in the list becomes an export of the kernel image */
static void load_export_names( const char *path )
{
    char line[128], name[64], kind[16];
    unsigned int count = 0;
    FILE *f = fopen( path, "r" );

    if (!f) { out( "note: no export list at %s; the kernel image exports only what the driver imports\n", path ); return; }
    while (fgets( line, sizeof(line), f ))
    {
        int n = sscanf( line, "%63s %15s", name, kind );
        if (n < 1 || name[0] == '#') continue;
        import_address( "ntoskrnl.exe", name, n == 2 && !strcmp( kind, "data" ) );
        count++;
    }
    fclose( f );
    out( "kernel: %u export names from %s\n", count, path );
}

static void map_kernel_image(void)
{
    static const struct { const char *name; u32 va, size, chars; } sections[3] =
    {
        { ".text",  STUB_VA - KERNEL_VA,   STUB_SIZE,   0x60000020 },
        { ".data",  DATA_VA - KERNEL_VA,   DATA_SIZE,   0xc0000040 },
        { ".edata", EXPORT_VA - KERNEL_VA, EXPORT_SIZE, 0x40000040 },
    };
    u8 *hdr = map_obj( KERNEL_VA, PAGE, PTE_P | PTE_NX, "KernelImageHeaders" ), *nt = hdr + 0x80, *opt = nt + 24;
    u64 q;
    u32 v, i;

    map_new( STUB_VA, STUB_SIZE, PTE_P );
    map_new( STUB_VA + STUB_SIZE, DATA_VA - STUB_VA - STUB_SIZE, PTE_P | PTE_NX );   /* zero fill, so the image has no hole */
    map_obj( DATA_VA, DATA_SIZE, PTE_P | PTE_W | PTE_NX, "KernelImageData" );

    v = 0x5a4d;            memcpy( hdr, &v, 2 );
    v = 0x80;              memcpy( hdr + 0x3c, &v, 4 );
    v = 0x4550;            memcpy( nt, &v, 4 );
    v = 0x8664;            memcpy( nt + 4, &v, 2 );
    v = 3;                 memcpy( nt + 6, &v, 2 );            /* NumberOfSections */
    v = 0xf0;              memcpy( nt + 20, &v, 2 );           /* SizeOfOptionalHeader */
    v = 0x22;              memcpy( nt + 22, &v, 2 );           /* executable, large address aware */
    v = 0x20b;             memcpy( opt, &v, 2 );
    v = STUB_SIZE;         memcpy( opt + 4, &v, 4 );           /* SizeOfCode */
    v = STUB_VA - KERNEL_VA; memcpy( opt + 20, &v, 4 );        /* BaseOfCode */
    q = KERNEL_VA;         memcpy( opt + 24, &q, 8 );          /* ImageBase */
    v = PAGE;              memcpy( opt + 32, &v, 4 );          /* SectionAlignment */
                           memcpy( opt + 36, &v, 4 );          /* FileAlignment */
                           memcpy( opt + 60, &v, 4 );          /* SizeOfHeaders */
    v = 10;                memcpy( opt + 40, &v, 2 );          /* MajorOperatingSystemVersion */
                           memcpy( opt + 48, &v, 2 );          /* MajorSubsystemVersion */
    v = KERNEL_SIZE;       memcpy( opt + 56, &v, 4 );          /* SizeOfImage */
    v = 1;                 memcpy( opt + 68, &v, 2 );          /* Subsystem: native */
    v = 16;                memcpy( opt + 108, &v, 4 );         /* NumberOfRvaAndSizes */
    v = EXPORT_VA - KERNEL_VA; memcpy( opt + 112, &v, 4 );     /* export directory */
    v = EXPORT_SIZE;       memcpy( opt + 116, &v, 4 );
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
static void build_kernel_exports(void)
{
    u8 *dir, *funcs, *names, *ords, *strings;
    u32 i, v, str_off = 0, base = EXPORT_VA - KERNEL_VA;

    for (i = 0; i < import_count; i++) if (is_kernel_dll( imports[i].dll )) export_order[export_count++] = i;
    qsort( export_order, export_count, sizeof(export_order[0]), compare_exports );

    dir     = map_obj( EXPORT_VA,           PAGE,              PTE_P | PTE_NX, "KernelExportDirectory" );
    funcs   = map_obj( EXPORT_VA + 0x1000,  MAX_IMPORTS * 4,   PTE_P | PTE_NX, "KernelExportAddresses" );
    names   = map_new( EXPORT_VA + 0x5000,  MAX_IMPORTS * 4,   PTE_P | PTE_NX );
    ords    = map_new( EXPORT_VA + 0x9000,  MAX_IMPORTS * 2,   PTE_P | PTE_NX );
    strings = map_new( EXPORT_VA + 0xb000,  EXPORT_SIZE - 0xb000, PTE_P | PTE_NX );

    strcpy( (char *)dir + 0x40, "ntoskrnl.exe" );
    v = base + 0x40;       memcpy( dir + 12, &v, 4 );          /* Name */
    v = 1;                 memcpy( dir + 16, &v, 4 );          /* Base */
    v = export_count;      memcpy( dir + 20, &v, 4 );          /* NumberOfFunctions */
                           memcpy( dir + 24, &v, 4 );          /* NumberOfNames */
    v = base + 0x1000;     memcpy( dir + 28, &v, 4 );          /* AddressOfFunctions */
    v = base + 0x5000;     memcpy( dir + 32, &v, 4 );          /* AddressOfNames */
    v = base + 0x9000;     memcpy( dir + 36, &v, 4 );          /* AddressOfNameOrdinals */

    for (i = 0; i < export_count; i++)
    {
        const struct import *imp = &imports[export_order[i]];
        u16 ord = i;

        v = imp->va - KERNEL_VA;        memcpy( funcs + i * 4, &v, 4 );
        v = base + 0xb000 + str_off;    memcpy( names + i * 4, &v, 4 );
        memcpy( ords + i * 2, &ord, 2 );
        if (str_off + strlen( imp->name ) + 1 > EXPORT_SIZE - 0xb000) die( "export name area exhausted" );
        strcpy( (char *)strings + str_off, imp->name );
        str_off += strlen( imp->name ) + 1;
    }
    out( "kernel: synthetic ntoskrnl.exe at %#llx-%#llx with %u exports\n", KERNEL_VA, KERNEL_VA + KERNEL_SIZE,
         export_count );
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
            if (va >= DATA_VA && va < EXC_VA) ndata++; else nfunc++;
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

/* enough of the kernel printf to show what a driver reports */
static void guest_printf( u64 fmt_va, unsigned int first_arg )
{
    char fmt[512], piece[600], spec[32];
    unsigned int n = first_arg, i, j;

    snprintf( fmt, sizeof(fmt), "%s", gstr( fmt_va, 0, sizeof(fmt) - 1 ) );
    out( "  | " );
    for (i = 0; fmt[i]; i++)
    {
        int longlong = 0, wide = 0;

        if (fmt[i] == '\n') { out( fmt[i + 1] ? "\n  | " : "" ); continue; }
        if (fmt[i] != '%') { out( "%c", fmt[i] ); continue; }
        if (fmt[i + 1] == '%') { out( "%%" ); i++; continue; }
        j = 0;
        spec[j++] = '%';
        for (i++; fmt[i] && strchr( "-+ #0123456789.", fmt[i] ) && j < 20; i++) spec[j++] = fmt[i];
        for (;; i++)
        {
            if (fmt[i] == 'l') longlong++;
            else if (fmt[i] == 'w') wide = 1;
            else if (fmt[i] == 'h') ;
            else if (fmt[i] == 'I' && fmt[i + 1] == '6' && fmt[i + 2] == '4') { longlong = 2; i += 2; }
            else if (fmt[i] == 'z' || fmt[i] == 'I') longlong = 2;
            else break;
        }
        switch (fmt[i])
        {
        case 'p':
            out( "%016" PRIX64, arg( n++ ) );
            break;
        case 'x': case 'X': case 'u': case 'd': case 'i':
            spec[j++] = 'l'; spec[j++] = 'l'; spec[j++] = fmt[i]; spec[j] = 0;
            if (longlong >= 2) snprintf( piece, sizeof(piece), spec, arg( n++ ) );
            else if (fmt[i] == 'd' || fmt[i] == 'i') snprintf( piece, sizeof(piece), spec, (long long)(int32_t)arg( n++ ) );
            else snprintf( piece, sizeof(piece), spec, (unsigned long long)(u32)arg( n++ ) );
            out( "%s", piece );
            break;
        case 'c':
            out( "%c", (char)arg( n++ ) );
            break;
        case 's':
            out( "%s", gstr( arg( n++ ), wide, 400 ) );
            break;
        case 'S':
            out( "%s", gstr( arg( n++ ), 1, 400 ) );
            break;
        case 'Z':   /* %wZ: UNICODE_STRING, %Z: ANSI_STRING */
        {
            u64 us = arg( n++ );
            u16 len = 0;
            gread( us, &len, 2 );
            out( "%s", gstr( gread64( us + 8 ), wide, wide ? len / 2 : len ) );
            break;
        }
        default:
            out( "%%?%c", fmt[i] );
            if (!fmt[i]) i--;
            break;
        }
    }
    out( "\n" );
}

typedef int (*impl_fn)(void);   /* returns 0 when the call was implemented; rax is the result */

static int impl_DbgPrint(void)   { guest_printf( arg( 0 ), 1 ); regs.rax = 0; return 0; }
static int impl_DbgPrintEx(void) { guest_printf( arg( 2 ), 3 ); regs.rax = 0; return 0; }

static int impl_ExAllocatePoolWithTag(void) { regs.rax = pool_alloc( arg( 1 ) ); return 0; }
static int impl_ExAllocatePool(void)        { regs.rax = pool_alloc( arg( 1 ) ); return 0; }
/* the bump allocator never reuses memory; freed blocks simply stay mapped */
static int impl_ExFreePoolWithTag(void)     { regs.rax = 0; return 0; }

static int impl_KeQueryActiveProcessorCountEx(void) { regs.rax = 1; return 0; }
static int impl_KeGetCurrentIrql(void)              { regs.rax = 0; return 0; }   /* PASSIVE_LEVEL */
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

    if (pc - KERNEL_VA < KERNEL_SIZE) base = KERNEL_VA;
    else if (pc - image_base < image_size) base = image_base;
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
    { "KeGetCurrentProcessorNumberEx",  impl_KeGetCurrentProcessorNumberEx },
    { "RtlInitUnicodeString",           impl_RtlInitUnicodeString },
    { "RtlPcToFileHeader",              impl_RtlPcToFileHeader },
    { "RtlDuplicateUnicodeString",      impl_RtlDuplicateUnicodeString },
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
    u8 *kpcr = map_obj( KPCR_VA, 2 * PAGE, PTE_P | PTE_W | PTE_NX, "ProcessorControlRegion" );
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
    (void)process;   /* reserved for the current process object */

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
        if (!strcmp( watches[i].name, "KernelExportAddresses" ) && (pa - watches[i].pa) / 4 < export_count)
            watch_line( "watch: %s export address of %s from %s\n", run->mmio.is_write ? "write" : "read",
                        imports[export_order[(pa - watches[i].pa) / 4]].name, where( regs.rip ) );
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
    const char *path = NULL, *service = "driver", *exports_path = "ntoskrnl.exports";
    u64 driver_object, registry_path, calls = 0, ticks = 0, limit_ms = 10000, max_calls = 100000;
    int kvm, vm, i;

    for (i = 1; i < argc; i++)
    {
        if (!strcmp( argv[i], "-q" )) verbose = 0;
        else if (!strcmp( argv[i], "-v" )) verbose = 2;
        else if (!strcmp( argv[i], "-w" )) watch_enabled = 1;
        else if (!strcmp( argv[i], "-n" ) && i + 1 < argc) service = argv[++i];
        else if (!strcmp( argv[i], "-l" ) && i + 1 < argc) lock_mode = atoi( argv[++i] );
        else if (!strcmp( argv[i], "-e" ) && i + 1 < argc) exports_path = argv[++i];
        else if (!strcmp( argv[i], "-t" ) && i + 1 < argc) limit_ms = strtoull( argv[++i], NULL, 0 );
        else if (!path) path = argv[i];
    }
    if (!path)
    {
        fprintf( stderr, "usage: ntvm [-q|-v] [-w] [-l 0|1|2] [-e export-list] [-n service-name] [-t timeout-ms] driver.sys\n" );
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
    map_kernel_image();
    map_new( STACK_TOP - STACK_SIZE, STACK_SIZE, PTE_P | PTE_W | PTE_NX );
    kusd_init();
    load_export_names( exports_path );
    load_image( path );
    setup_kernel_objects( &driver_object, &registry_path, service );
    build_kernel_exports();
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
            if (++ticks >= limit_ms)
            {
                dump_regs( "result: TIMEOUT, the entry point did not return" );
                summary();
                return 4;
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
                summary();
                return (u32)regs.rax ? 1 : 0;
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
                unsigned int idx = (regs.rip - STUB_VA) / 8, k;   /* rip is at or just after the 2-byte out */
                struct import *imp = &imports[idx];
                u64 ret = gread64( regs.rsp );
                impl_fn fn = NULL;

                if (idx >= import_count) die( "exit from an unknown stub at %#llx", regs.rip );
                imp->calls++;
                calls++;
                for (k = 0; k < sizeof(impls) / sizeof(impls[0]); k++)
                    if (!strcmp( impls[k].name, imp->name )) fn = impls[k].fn;
                if (verbose)
                    out( "call %s(%#llx, %#llx, %#llx, %#llx) from %s\n", imp->name, regs.rcx, regs.rdx, regs.r8,
                         regs.r9, where( ret ) );
                if (!fn || fn())
                {
                    out( "result: STOPPED at the first call that is not implemented: %s!%s, called from %s "
                         "after %" PRIu64 " import calls\n", imp->dll, imp->name, where( ret ), calls - 1 );
                    summary();
                    return 3;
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
    }
}
