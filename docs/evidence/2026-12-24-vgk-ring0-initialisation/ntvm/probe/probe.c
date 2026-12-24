/*
 * Benign probe driver: reports what driver code can observe about where and
 * how it runs. It succeeds only in a kernel execution context (ring 0, system
 * address space). Built with MinGW, no CRT.
 */
typedef unsigned long long u64;
typedef unsigned int u32;
typedef unsigned short u16;

#define IMPORT __declspec(dllimport)
IMPORT u32 __cdecl DbgPrint( const char *format, ... );
IMPORT void * __stdcall ExAllocatePoolWithTag( int type, u64 size, u32 tag );
IMPORT void __stdcall ExFreePoolWithTag( void *ptr, u32 tag );
IMPORT extern void *MmHighestUserAddress;
IMPORT extern char KeNumberProcessors;

#define STATUS_SUCCESS       0
#define STATUS_UNSUCCESSFUL  ((long)0xc0000001)

static int failures;

static void check( int ok, const char *what, u64 value )
{
    DbgPrint( "%s %s: %p\n", ok ? "ok  " : "FAIL", what, (void *)value );
    if (!ok) failures++;
}

long __stdcall DriverEntry( void *driver_object, void *registry_path )
{
    u32 eax = 1, ebx = 0, ecx = 0, edx = 0, msr_lo, msr_hi;
    u64 limit = (u64)MmHighestUserAddress, flags, self, cr0, cr3, cr4, tick;
    u16 cs, ss;
    void *pool;
    int local;

    __asm__ volatile ("movw %%cs, %0" : "=r" (cs));
    __asm__ volatile ("movw %%ss, %0" : "=r" (ss));
    __asm__ volatile ("pushfq; popq %0" : "=r" (flags));
    __asm__ volatile ("movq %%gs:0x18, %0" : "=r" (self));
    __asm__ volatile ("cpuid" : "+a" (eax), "+b" (ebx), "+c" (ecx), "+d" (edx));

    DbgPrint( "probe: highest user address %p, processors %u, hypervisor bit %u, eflags %x\n",
              (void *)limit, (u32)KeNumberProcessors, ecx >> 31, (u32)flags );

    check( !(cs & 3), "code segment has privilege level 0, cs", cs );
    check( !(ss & 3), "stack segment has privilege level 0, ss", ss );
    check( (u64)DriverEntry > limit, "code is in system address space", (u64)DriverEntry );
    check( (u64)&local > limit, "stack is in system address space", (u64)&local );
    check( (u64)driver_object > limit, "driver object is in system address space", (u64)driver_object );
    check( (u64)registry_path > limit, "registry path is in system address space", (u64)registry_path );
    pool = ExAllocatePoolWithTag( 0, 16, 0x626f7250 );
    check( (u64)pool > limit, "pool is in system address space", (u64)pool );
    if (pool) ExFreePoolWithTag( pool, 0x626f7250 );
    check( (u64)DbgPrint > limit, "ntoskrnl.exe export is in system address space", (u64)DbgPrint );
    check( self > limit, "gs:[0x18] is in system address space", self );

    /* the shared data page is readable at its kernel address */
    tick = *(volatile u64 *)0xfffff78000000320ull;
    DbgPrint( "probe: tick count %I64u, multiplier %x\n", tick, *(volatile u32 *)0xfffff78000000004ull );

    /* privileged instructions; outside ring 0 these fault */
    __asm__ volatile ("movq %%cr0, %0" : "=r" (cr0));
    __asm__ volatile ("movq %%cr3, %0" : "=r" (cr3));
    __asm__ volatile ("movq %%cr4, %0" : "=r" (cr4));
    __asm__ volatile ("rdmsr" : "=a" (msr_lo), "=d" (msr_hi) : "c" (0xc0000080));
    DbgPrint( "probe: cr0 %p cr3 %p cr4 %p efer %x\n", (void *)cr0, (void *)cr3, (void *)cr4, msr_lo );
    check( (cr0 & 0x80000001) == 0x80000001, "cr0 has paging and protection enabled", cr0 );
    check( (msr_lo & 0x500) == 0x500, "efer has long mode enabled and active", msr_lo );

    DbgPrint( "probe: %u checks failed\n", failures );
    return failures ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
}
