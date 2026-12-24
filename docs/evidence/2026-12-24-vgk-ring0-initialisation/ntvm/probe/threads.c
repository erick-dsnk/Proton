/*
 * Test driver for the ntvm scheduler: a system thread, events, a timer, a
 * delay and a wait on the thread object. Built with MinGW, no CRT.
 */
typedef unsigned long long u64;
typedef unsigned int u32;

#define IMPORT __declspec(dllimport)
IMPORT u32 __cdecl DbgPrint( const char *format, ... );
IMPORT long __stdcall PsCreateSystemThread( void **handle, u32 access, void *attr, void *process, void *cid,
                                            void (__stdcall *start)(void *), void *context );
IMPORT long __stdcall PsTerminateSystemThread( long status );
IMPORT void __stdcall KeInitializeEvent( void *event, int type, unsigned char state );
IMPORT long __stdcall KeSetEvent( void *event, long increment, unsigned char wait );
IMPORT long __stdcall KeWaitForSingleObject( void *object, int reason, char mode, unsigned char alertable, long long *timeout );
IMPORT long __stdcall KeDelayExecutionThread( char mode, unsigned char alertable, long long *interval );
IMPORT void __stdcall KeInitializeTimerEx( void *timer, int type );
IMPORT unsigned char __stdcall KeSetTimerEx( void *timer, long long due, long period, void *dpc );
IMPORT long __stdcall ObReferenceObjectByHandle( void *handle, u32 access, void *type, char mode, void **object, void *info );
IMPORT long __stdcall ZwClose( void *handle );
IMPORT u64 __stdcall PsGetCurrentThreadId( void );

static u64 request[3], reply[3], timer[8];   /* KEVENT is 0x18 bytes, KTIMER 0x40 */
static volatile int counter, failures;

static void check( int ok, const char *what, u64 value )
{
    DbgPrint( "%s %s: %I64x\n", ok ? "ok  " : "FAIL", what, value );
    if (!ok) failures++;
}

static void __stdcall worker( void *context )
{
    long long delay = -200000;   /* 20 ms */

    check( context == (void *)0x1234, "worker got its context", (u64)context );
    check( PsGetCurrentThreadId() != 8, "worker has its own thread id", PsGetCurrentThreadId() );
    KeWaitForSingleObject( request, 0, 0, 0, 0 );
    counter = 1;
    KeDelayExecutionThread( 0, 0, &delay );
    counter = 2;
    KeSetEvent( reply, 0, 0 );
    PsTerminateSystemThread( 0 );
    counter = 99;                /* not reached */
}

long __stdcall DriverEntry( void *driver_object, void *registry_path )
{
    long long short_timeout = -100000, long_timeout = -20000000;   /* 10 ms, 2 s */
    void *handle = 0, *object = 0;
    long status;

    KeInitializeEvent( request, 1, 0 );
    KeInitializeEvent( reply, 1, 0 );
    status = PsCreateSystemThread( &handle, 0x1fffff, 0, 0, 0, worker, (void *)0x1234 );
    check( !status && handle, "thread created", (u64)status );

    status = KeWaitForSingleObject( reply, 0, 0, 0, &short_timeout );
    check( status == 0x102, "wait times out while the worker is blocked", (u64)status );
    check( counter == 0, "worker has not passed its wait", counter );

    KeSetEvent( request, 0, 0 );
    status = KeWaitForSingleObject( reply, 0, 0, 0, &long_timeout );
    check( status == 0, "wait is satisfied by the worker", (u64)status );
    check( counter == 2, "worker ran its delay", counter );
    status = KeWaitForSingleObject( reply, 0, 0, 0, &short_timeout );
    check( status == 0x102, "synchronization event was reset by the wait", (u64)status );

    status = ObReferenceObjectByHandle( handle, 0x1fffff, 0, 0, &object, 0 );
    check( !status && object, "thread object from handle", (u64)object );
    status = KeWaitForSingleObject( object, 0, 0, 0, &long_timeout );
    check( status == 0 && counter == 2, "thread object is signalled when the thread ends", (u64)status );
    ZwClose( handle );

    KeInitializeTimerEx( timer, 0 );
    KeSetTimerEx( timer, -300000, 0, 0 );   /* 30 ms */
    status = KeWaitForSingleObject( timer, 0, 0, 0, &short_timeout );
    check( status == 0x102, "timer is not signalled early", (u64)status );
    status = KeWaitForSingleObject( timer, 0, 0, 0, &long_timeout );
    check( status == 0, "timer becomes signalled", (u64)status );

    DbgPrint( "threads: %u checks failed\n", failures );
    return failures ? (long)0xc0000001 : 0;
}
