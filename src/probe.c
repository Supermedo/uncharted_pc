/* Minimal x86-64 native loader experiment. Not a PS4 emulator or game port. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <inttypes.h>
#include <time.h>
#include <cpuid.h>
#include "runtime.h"
#include "gpu/bbgpu.h"
#ifdef _WIN32
#include "red_zone.h"
#endif
#include "cpu_patch.h"
#if !defined(__x86_64__) || !defined(__GNUC__)
#error This prototype requires x86-64 GCC or Clang (including MinGW).
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <malloc.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#endif

typedef struct { uint64_t address, size, flags; } Segment;
typedef struct { uint64_t target, kind, value, addend; } Reloc;
static char (*names)[128];
static uint64_t import_count;
static unsigned char *image;
static size_t page_size;
typedef struct { uint64_t base, size, init, tls_address, tls_memsz, tls_filesz, tls_module; } LinkedModule;
static LinkedModule modules[16];
static uint64_t module_count;
static int entered_game;
static int gpu_enabled;
int vulkan_smoke(void);

static void fail(const char *message) { fprintf(stderr, "ERROR: %s\n", message); exit(1); }
static uint64_t read64(FILE *f) {
    unsigned char b[8];
    if (fread(b, 1, 8, f) != 8) fail("truncated boot file");
    uint64_t n = 0;
    for (int i = 7; i >= 0; --i) n = (n << 8) | b[i];
    return n;
}
static size_t round_page(size_t size) { return (size + page_size - 1) & ~(page_size - 1); }
#ifdef _WIN32
/* BB_WATCH=offset:type,... (diagnosis): guest image variables printed every 5 seconds.
 * Types: f float, d double, b byte, i int32, q int64. */
/* BB_POKE=offset:type=value,... (experiments): written before each print. */
static void apply_pokes(void) {
    const char *p=getenv("BB_POKE");
    while (p && *p) {
        char *end; uint64_t offset=strtoull(p,&end,16);
        char type=*end==':' ? end[1] : 'f';
        const char *value=strchr(end,'=');
        if (!value) break;
        unsigned char *at=image+offset;
        if (type=='d') *(double *)at=strtod(value+1,NULL);
        else if (type=='b') *at=(unsigned char)strtoul(value+1,NULL,0);
        else if (type=='i') *(int32_t *)at=(int32_t)strtol(value+1,NULL,0);
        else *(float *)at=strtof(value+1,NULL);
        p=strchr(value,',');
        if (p) ++p;
    }
}
static DWORD WINAPI watch_thread(void *argument) {
    const char *list=argument;
    for (;;) {
        Sleep(5000);
        apply_pokes();
        char line[1024]; size_t used=0;
        for (const char *p=list; *p && used<sizeof(line)-64; ) {
            char *end; uint64_t offset=strtoull(p,&end,16);
            char type=*end==':' ? end[1] : 'f';
            const unsigned char *at=image+offset;
            if (type=='d') used+=snprintf(line+used,sizeof(line)-used," %llx=%g",(unsigned long long)offset,*(const double *)at);
            else if (type=='b') used+=snprintf(line+used,sizeof(line)-used," %llx=%u",(unsigned long long)offset,*at);
            else if (type=='i') used+=snprintf(line+used,sizeof(line)-used," %llx=%d",(unsigned long long)offset,*(const int32_t *)at);
            else if (type=='q') used+=snprintf(line+used,sizeof(line)-used," %llx=%lld",(unsigned long long)offset,*(const long long *)at);
            else used+=snprintf(line+used,sizeof(line)-used," %llx=%g",(unsigned long long)offset,*(const float *)at);
            p=strchr(end,',');
            if (!p) break;
            ++p;
        }
        printf("Watch:%s\n",line);
        fflush(stdout);
    }
    return 0;
}
#endif
static void *allocate(size_t size) {
    void *low=runtime_low_map(size,PROT_READ|PROT_WRITE);
    if (low) return low;
#ifdef _WIN32
    void *p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) fail("VirtualAlloc failed");
#else
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) fail("mmap failed");
#endif
    return p;
}
static void protect(void *p, size_t size, unsigned flags) {
#ifdef _WIN32
    DWORD old, mode = PAGE_NOACCESS;
    if (flags & 1) mode = (flags & 2) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    else if (flags & 2) mode = PAGE_READWRITE;
    else if (flags & 4) mode = PAGE_READONLY;
    if (!VirtualProtect(p, size, mode, &old)) fail("VirtualProtect failed");
    FlushInstructionCache(GetCurrentProcess(), p, size);
#else
    int mode = ((flags & 4) ? PROT_READ : 0) | ((flags & 2) ? PROT_WRITE : 0) | ((flags & 1) ? PROT_EXEC : 0);
    if (mprotect(p, size, mode)) fail("mprotect failed");
#endif
}
static ABI __attribute__((noreturn)) void unresolved(uint32_t id, uintptr_t argument) {
    if (id >= import_count) fail("bad import trap index");
    printf("STOP: first unsupported PS4 import: %s (index %u)\n", names[id], id);
    printf("API: %s\n", runtime_import_name(names[id]));
    printf("Caller return offset: 0x%" PRIxPTR "; first argument: 0x%" PRIxPTR "\n",
           (uintptr_t)__builtin_return_address(0) - (uintptr_t)image, argument);
    uintptr_t caller=(uintptr_t)__builtin_return_address(0)-(uintptr_t)image;
    for (uint64_t m=0;m<module_count;++m)
        if (caller>=modules[m].base && caller-modules[m].base<modules[m].size)
            printf("Caller in linked module %" PRIu64 " (%s): +0x%" PRIxPTR "\n",m,m==0 ? "libc.prx" : "system module",caller-modules[m].base);
    runtime_report();
    puts(entered_game ? "Original guest entry instructions executed; game initialization is incomplete." :
                        "Native libc initialization is incomplete; game entry has not run.");
    fflush(NULL);
    runtime_quit(20); /* no destructors: GPU, audio and guest threads are still running */
}
void runtime_quit(int code) {
    static volatile long quitting;
    fflush(NULL);
    if (!__atomic_exchange_n(&quitting,1,__ATOMIC_ACQ_REL) && gpu_enabled) bbgpu_prepare_exit();
    fflush(NULL);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(),(UINT)code);
#endif
    _exit(code);
}
#ifndef _WIN32
/* enter_on_stack(entry, arg0, arg1, stack_top): call entry(arg0,arg1) on a new stack. */
void enter_on_stack(void *entry, void *arg0, void *arg1, void *top);
__asm__(".text\n.globl enter_on_stack\nenter_on_stack:\n"
        " push %rbp\n mov %rsp,%rbp\n and $-16,%rcx\n mov %rcx,%rsp\n"
        " mov %rdi,%rax\n mov %rsi,%rdi\n mov %rdx,%rsi\n call *%rax\n"
        " mov %rbp,%rsp\n pop %rbp\n ret\n");
#endif
static ABI void guest_exit(void) { puts("Runtime: process finalizer callback reached"); }
/* The game is built for the PS4's AMD Jaguar CPU: AVX throughout, and BMI1 (andn, bextr, blsi, blsr,
 * tzcnt), MOVBE, LZCNT and POPCNT in thousands of places, its libc's string functions among them.
 * Without them it stopped at the first one with an illegal instruction (0xc000001d in libc.prx
 * while module 0 initialized), except LZCNT, which older Intel CPUs run as BSR (other results).
 * Exit code 24 with a message instead; BB_SKIP_CPU_CHECK=1 starts anyway. BMI1, LZCNT and MOVBE
 * are rewritten before the game starts (cpu_patch.c) unless BB_CPU_PATCH=0. */
static void check_cpu(void) {
    if (getenv("BB_SKIP_CPU_CHECK")) return;
    unsigned a=0, b=0, c=0, d=0, basic=0, leaf7=0, extended=0;
    if (__get_cpuid(1,&a,&b,&c,&d)) basic=c;
    if (__get_cpuid_max(0,NULL)>=7) { __cpuid_count(7,0,a,b,c,d); leaf7=b; }    if (__get_cpuid(0x80000001,&a,&b,&c,&d)) extended=c;
    int avx=0;
    if (((basic>>27)&1) && ((basic>>28)&1)) { /* OSXSAVE and AVX: the OS also has to save YMM state */
        unsigned low, high;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        avx=(low&6)==6;
    }
    const struct { int present; const char *name; } features[]={
        {avx,"AVX"}, {(leaf7>>3)&1,"BMI1"}, {(basic>>22)&1,"MOVBE"}, {(extended>>5)&1,"LZCNT"},
        {(basic>>23)&1,"POPCNT"}, {(basic>>20)&1,"SSE4.2"},
    };
    char missing[64]="";
    const char *patch=getenv("BB_CPU_PATCH");
    const int rewrite=!patch || strcmp(patch,"0");
    int no_movbe=0;
    for (size_t i=0;i<sizeof(features)/sizeof(*features);++i) {
        if (features[i].present) continue;
        if (rewrite && (!strcmp(features[i].name,"BMI1") || !strcmp(features[i].name,"LZCNT") ||
                        !strcmp(features[i].name,"MOVBE"))) continue;
#ifdef _WIN32
        /* MOVBE alone (AMD FX): the fault handler does it (emulate_movbe). */
        if (!strcmp(features[i].name,"MOVBE")) { no_movbe=1; continue; }
#endif
        if (*missing) strcat(missing,", ");
        strcat(missing,features[i].name);
    }
    if (!*missing) {
        if (no_movbe) printf("CPU: no MOVBE, the game's MOVBE instructions are emulated (slower)\n");
        return;
    }
    unsigned words[12]={0};
    char brand[49]="";
    if (__get_cpuid_max(0x80000000,NULL)>=0x80000004)
        for (unsigned i=0;i<3;++i) __get_cpuid(0x80000002+i,&words[i*4],&words[i*4+1],&words[i*4+2],&words[i*4+3]);
    memcpy(brand,words,48);
    for (size_t n=strlen(brand); n && brand[n-1]==' '; --n) brand[n-1]=0;
    const char *name=brand;
    while (*name==' ') ++name;
    if (!*name) name="unknown processor";
    fprintf(stderr,"STOP: unsupported CPU %s: missing %s (needs Intel Core 4th generation or newer, or AMD Ryzen)\n",name,missing);
#ifdef _WIN32
    char text[512];
    snprintf(text,sizeof(text),"This processor cannot run the game:\n%s\n\nMissing instructions: %s\n\n"
             "The game uses instructions of the PS4's processor. They need an Intel Core of the 4th "
             "generation (Haswell, 2013) or newer, or an AMD Ryzen.",name,missing);
    MessageBoxA(NULL,text,"Uncharted",MB_OK|MB_ICONERROR|MB_SETFOREGROUND);
#endif
    exit(24);
}
#ifdef _WIN32
static void describe_address(char *out, size_t size, uintptr_t address) {
    HMODULE module=NULL;
    char name[MAX_PATH]="?";
    if (image && address-(uintptr_t)image<0x20000000) { snprintf(out,size,"guest offset 0x%" PRIxPTR,address-(uintptr_t)image); return; }
    uint64_t site;
    if (red_zone_site(address,&site)) { snprintf(out,size,"red-zone thunk for guest offset %#" PRIx64,site); return; }
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)address,&module) && module) {
        GetModuleFileNameA(module,name,sizeof(name));
        const char *base=strrchr(name,'\\');
        snprintf(out,size,"%s+0x%" PRIxPTR,base ? base+1 : name,address-(uintptr_t)module);
        return;
    }
    snprintf(out,size,"%p",(void *)address);
}
/* An address in committed executable memory (a return address candidate). */
static int executable_address(uintptr_t address) {
    MEMORY_BASIC_INFORMATION m;
    if (address<0x10000 || !VirtualQuery((const void *)address,&m,sizeof(m)) || m.State!=MEM_COMMIT) return 0;
    return (m.Protect&(PAGE_EXECUTE|PAGE_EXECUTE_READ|PAGE_EXECUTE_READWRITE|PAGE_EXECUTE_WRITECOPY))!=0;
}
/* After the report: the stack as a list of addresses in executable memory (return address
 * candidates, not a verified call chain: rbp is not a frame pointer in drivers and optimised
 * host code, and a call to a bad pointer leaves only [rsp]). Bounded by the TEB stack (fibers
 * set it to their own) and by what can be read. */
static void scan_stack(uintptr_t sp) {
    uintptr_t top, limit; /* NT_TIB StackBase, StackLimit (gs:[8], gs:[16]; NtCurrentTeb trips -Warray-bounds) */
    __asm__ volatile("mov %%gs:8,%0\n mov %%gs:16,%1" : "=r"(top), "=r"(limit));
    if (sp<limit || sp>=top || top-sp>32768) top=sp+32768;
    char where[MAX_PATH+64];
    uintptr_t last=0;
    int shown=0;
    for (uintptr_t at=sp&~(uintptr_t)7; at<top && shown<24; at+=8) {
        uint64_t value;
        SIZE_T got=0;
        if (!ReadProcessMemory(GetCurrentProcess(),(const void *)at,&value,sizeof(value),&got) || got!=sizeof(value)) break;
        if (value==last || !executable_address((uintptr_t)value)) continue;
        describe_address(where,sizeof(where),(uintptr_t)value);
        fprintf(stderr,"  stack+0x%04" PRIxPTR " %s\n",at-sp,where);
        last=value; ++shown;
    }
}
/* user/crash.dmp (threads, modules, stacks and the memory they point at): a later crash can be
 * read with a debugger. dbghelp is loaded at start (not in a crashed process); the dump is
 * written by a helper thread that gets 15 s: a lock held by the faulting code (heap, loader)
 * then costs the dump, never a hung process. BB_NO_CRASH_DUMP=1: none. */
typedef BOOL (WINAPI *MiniDumpWriteDumpFn)(HANDLE,DWORD,HANDLE,int,const void *,const void *,const void *);
static MiniDumpWriteDumpFn crash_dump_write;
static char crash_dump_path[MAX_PATH];
static struct { DWORD thread; EXCEPTION_POINTERS *pointers; BOOL client; } crash_exception;
static void crash_dump_configure(const char *user) {
    if (getenv("BB_NO_CRASH_DUMP")) return;
    snprintf(crash_dump_path,sizeof(crash_dump_path),"%s\\crash.dmp",user);
    HMODULE dbghelp=LoadLibraryA("dbghelp.dll");
    if (dbghelp) crash_dump_write=(MiniDumpWriteDumpFn)(void *)GetProcAddress(dbghelp,"MiniDumpWriteDump");
}
static DWORD WINAPI crash_dump_thread(void *unused) {
    (void)unused;
    HANDLE file=CreateFileA(crash_dump_path,GENERIC_WRITE,0,NULL,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,NULL);
    if (file==INVALID_HANDLE_VALUE) return 1;
    /* MiniDumpWithIndirectlyReferencedMemory | WithUnloadedModules | WithProcessThreadData |
     * WithThreadInfo: no full memory (the guest maps gigabytes). */
    const BOOL ok=crash_dump_write(GetCurrentProcess(),GetCurrentProcessId(),file,0x40|0x20|0x100|0x1000,&crash_exception,NULL,NULL);
    CloseHandle(file);
    return ok ? 0 : 2;
}
static void write_crash_dump(EXCEPTION_POINTERS *info) {
    if (!crash_dump_write) return;
    crash_exception.thread=GetCurrentThreadId(); crash_exception.pointers=info; crash_exception.client=FALSE;
    HANDLE helper=CreateThread(NULL,0,crash_dump_thread,NULL,0,NULL);
    DWORD code=3;
    if (helper && WaitForSingleObject(helper,15000)==WAIT_OBJECT_0) GetExitCodeThread(helper,&code);
    if (code==0) fprintf(stderr,"Crash dump: %s\n",crash_dump_path);
    else fprintf(stderr,"Crash dump: not written (%s)\n",code==1 ? "cannot create the file" : code==2 ? "dbghelp failed" : "timed out");
}
static int fatal_reported;
static LONG fatal_exception(EXCEPTION_POINTERS *info) {
    if (__atomic_exchange_n(&fatal_reported,1,__ATOMIC_ACQ_REL)) { Sleep(INFINITE); }
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    const CONTEXT *c=info->ContextRecord;
    char where[MAX_PATH+64];
    describe_address(where,sizeof(where),(uintptr_t)c->Rip);
    char thread[96];
    const char *guest=runtime_thread_name_here(), *fiber=runtime_fiber_name_here();
    if (fiber) snprintf(thread,sizeof(thread),"thread %lu '%s', fiber '%s'",GetCurrentThreadId(),guest ? guest : "?",fiber);
    else if (guest) snprintf(thread,sizeof(thread),"thread %lu '%s'",GetCurrentThreadId(),guest);
    else snprintf(thread,sizeof(thread),"thread %lu, host",GetCurrentThreadId());
    if (record->ExceptionCode==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2)
        fprintf(stderr,"Fault: %s access to %p at %s (%s)\n",
                record->ExceptionInformation[0]==1 ? "write" : record->ExceptionInformation[0]==8 ? "execute" : "read",
                (void *)record->ExceptionInformation[1],where,thread);
    else
        fprintf(stderr,"Fault: exception 0x%08lx at %s (%s)\n",record->ExceptionCode,where,thread);
    fprintf(stderr,"  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n  rsi=%016llx rdi=%016llx rbp=%016llx rsp=%016llx\n",
            c->Rax,c->Rbx,c->Rcx,c->Rdx,c->Rsi,c->Rdi,c->Rbp,c->Rsp);
    if (gpu_enabled) bbgpu_dump_guest_writes(info);
    /* rbp chain (guest and host code keep frame pointers). */
    uintptr_t rbp=(uintptr_t)c->Rbp;
    for (int depth=0; depth<24 && rbp; ++depth) {
        uintptr_t frame[2];
        SIZE_T got=0;
        if (!ReadProcessMemory(GetCurrentProcess(),(void *)rbp,frame,sizeof(frame),&got) || got!=sizeof(frame) || frame[0]<=rbp) break;
        describe_address(where,sizeof(where),frame[1]);
        fprintf(stderr,"  #%d %s\n",depth,where);
        rbp=frame[0];
    }
    {
        uint64_t slot;
        SIZE_T got=0;
        if (ReadProcessMemory(GetCurrentProcess(),(const void *)(uintptr_t)c->Rsp,&slot,sizeof(slot),&got) && got==sizeof(slot)) {
            describe_address(where,sizeof(where),(uintptr_t)slot);
            fprintf(stderr,"  [rsp] %s%s\n",where,executable_address((uintptr_t)slot) ? "" : " (not code)");
        }
    }
    scan_stack((uintptr_t)c->Rsp);
    fflush(NULL);
    write_crash_dump(info);
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(),3);
    return EXCEPTION_CONTINUE_SEARCH;
}
/* AMD FX (Piledriver) has everything the PS4's code needs except MOVBE (byte-swapped loads and
 * stores, a few hundred places in each game). There it raises an illegal instruction: the load
 * or store is done here and the guest goes on after it (issue #251). Register operand forms do
 * not exist; segment and address-size prefixes are left to the fault report. */
static volatile LONG64 movbe_emulated;
/* Decodes a MOVBE with a memory operand at p (regs: Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi,
 * R8-R15, as in CONTEXT): its length, or 0 when it is not one. */
static int movbe_decode(const unsigned char *p, const uint64_t *regs, uint64_t rip, uint64_t *address,
                        int *reg, int *width, int *store) {
    int n=0, size16=0, rex=0;
    while (n<3 && p[n]==0x66) { size16=1; ++n; }
    if ((p[n]&0xf0)==0x40) rex=p[n++];
    if (p[n]!=0x0f || p[n+1]!=0x38 || (p[n+2]!=0xf0 && p[n+2]!=0xf1)) return 0;
    *store=p[n+2]==0xf1;
    n+=3;
    const unsigned char modrm=p[n++];
    const int mod=modrm>>6, rm=modrm&7;
    *reg=((modrm>>3)&7)|((rex&4)<<1);
    if (mod==3) return 0;
    uint64_t at=0;
    int rip_relative=0;
    if (rm==4) {
        const unsigned char sib=p[n++];
        const int index=((sib>>3)&7)|((rex&2)<<2), base=(sib&7)|((rex&1)<<3);
        if (index!=4) at+=regs[index]<<(sib>>6);
        if ((sib&7)==5 && mod==0) { int32_t d; memcpy(&d,p+n,4); n+=4; at+=(uint64_t)(int64_t)d; }
        else at+=regs[base];
    } else if (rm==5 && mod==0) {
        int32_t d; memcpy(&d,p+n,4); n+=4; at=(uint64_t)(int64_t)d; rip_relative=1;
    } else {
        at=regs[rm|((rex&1)<<3)];
    }
    if (mod==1) { at+=(uint64_t)(int64_t)(int8_t)p[n]; n+=1; }
    else if (mod==2) { int32_t d; memcpy(&d,p+n,4); n+=4; at+=(uint64_t)(int64_t)d; }
    if (rip_relative) at+=rip+(uint64_t)n;
    *address=at;
    *width=(rex&8) ? 8 : size16 ? 2 : 4;
    return n;
}
static int emulate_movbe(CONTEXT *c) {
    DWORD64 *regs=&c->Rax;
    uint64_t address;
    int reg, width, store;
    const int n=movbe_decode((const unsigned char *)(uintptr_t)c->Rip,(const uint64_t *)regs,c->Rip,
                             &address,&reg,&width,&store);
    if (!n) return 0;
    void *memory=(void *)(uintptr_t)address;
    if (store) {
        const uint64_t v=regs[reg];
        if (width==8) { uint64_t s=__builtin_bswap64(v); memcpy(memory,&s,8); }
        else if (width==4) { uint32_t s=__builtin_bswap32((uint32_t)v); memcpy(memory,&s,4); }
        else { uint16_t s=__builtin_bswap16((uint16_t)v); memcpy(memory,&s,2); }
    } else if (width==8) {
        uint64_t v; memcpy(&v,memory,8); regs[reg]=__builtin_bswap64(v);
    } else if (width==4) {
        uint32_t v; memcpy(&v,memory,4); regs[reg]=__builtin_bswap32(v);
    } else {
        uint16_t v; memcpy(&v,memory,2); regs[reg]=(regs[reg]&~(DWORD64)0xffff)|__builtin_bswap16(v);
    }
    c->Rip+=(DWORD64)n;
    InterlockedIncrement64(&movbe_emulated);
    return 1;
}
static LONG CALLBACK vectored_fault(EXCEPTION_POINTERS *info) {
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    DWORD code=record->ExceptionCode;
    /* Instructions this CPU lacks (cpu_patch.c): a rewritten breakpoint (Rip at the int3) or one
     * the scan missed continue in a thunk. */
    if (code==EXCEPTION_BREAKPOINT || code==EXCEPTION_ILLEGAL_INSTRUCTION) {
        uint64_t rip=info->ContextRecord->Rip;
        if (code==EXCEPTION_BREAKPOINT ? cpu_patch_breakpoint(&rip,rip) : cpu_patch_illegal(&rip)) {
            info->ContextRecord->Rip=rip;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2) {
        /* GPU page tracking (write-protected guest pages) is resolved first. */
        if (gpu_enabled && bbgpu_handle_fault(info,(void *)record->ExceptionInformation[1])) {
            red_zone_fault_handled(info->ContextRecord->Rip);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (runtime_fault_recover) {
            /* A speculative guest memory read (GPU draw preparation) faulted: the thread resumes
             * in bb_longjmp, outside the exception dispatcher, back at its recovery point. */
            unsigned long long *buffer=*runtime_fault_recover;
            runtime_fault_recover=NULL;
            CONTEXT *c=info->ContextRecord;
            c->Rsp=((c->Rsp-128)&~(DWORD64)15)-40;
            c->Rcx=(DWORD64)(uintptr_t)buffer;
            c->Rdx=1;
            c->Rip=(DWORD64)(uintptr_t)bb_longjmp;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code==EXCEPTION_ILLEGAL_INSTRUCTION && image &&
        (uintptr_t)info->ContextRecord->Rip-(uintptr_t)image<0x20000000 &&
        emulate_movbe(info->ContextRecord)) return EXCEPTION_CONTINUE_EXECUTION;
    if (code==EXCEPTION_ACCESS_VIOLATION || code==EXCEPTION_ILLEGAL_INSTRUCTION || code==EXCEPTION_PRIV_INSTRUCTION ||
        code==EXCEPTION_STACK_OVERFLOW || code==EXCEPTION_INT_DIVIDE_BY_ZERO || code==EXCEPTION_DATATYPE_MISALIGNMENT) {
        /* Faults in guest code, the loader or the runtime end the process with a report; drivers
         * and system libraries may handle their own exceptions. */
        uintptr_t rip=(uintptr_t)info->ContextRecord->Rip;
        HMODULE self=GetModuleHandleA(NULL), module=NULL;
        int ours=(image && rip-(uintptr_t)image<0x20000000) ||
                 (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)rip,&module) && module==self) ||
                 !module;
        if (ours) return fatal_exception(info);
    }
    /* BB_STRICT_HANDLES=1: a closed or invalid handle used anywhere is reported (diagnostics). */
    if (code==0xC0000008 /* STATUS_INVALID_HANDLE */) return fatal_exception(info);
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG WINAPI unhandled_fault(EXCEPTION_POINTERS *info) { return fatal_exception(info); }
/* Guest code reads its TCB with `mov rax, gs:[0]` (link_*.py rewrote fs:[0]); on Windows
 * the displacement becomes the TEB TLS slot that holds the guest TCB (runtime_thread.c). */
uint32_t runtime_thread_tcb_offset(void);
static uint64_t patch_tcb_loads(const Segment *segments, uint64_t count) {
    static const unsigned char load[]={0x65,0x48,0x8b,0x04,0x25,0,0,0,0};
    uint32_t displacement=runtime_thread_tcb_offset();
    uint64_t patched=0;
    for (uint64_t s=0;s<count;++s) {
        if (!(segments[s].flags&1) || segments[s].size<sizeof(load)) continue;
        unsigned char *at=image+segments[s].address, *end=at+segments[s].size-sizeof(load);
        for (; at<=end; ++at)
            if (at[0]==0x65 && !memcmp(at,load,sizeof(load))) { memcpy(at+5,&displacement,4); ++patched; at+=sizeof(load)-1; }
    }
    return patched;
}
#endif
#ifndef _WIN32
static void fault(int sig, siginfo_t *info, void *context) {
    /* Instructions this CPU lacks (cpu_patch.c): a rewritten breakpoint (rip after the int3) or
     * one the scan missed continue in a thunk. */
    if (sig == SIGTRAP || sig == SIGILL) {
        greg_t *rip = &((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
        uint64_t to = (uint64_t)*rip;
        if (sig == SIGTRAP ? cpu_patch_breakpoint(&to, to - 1) : cpu_patch_illegal(&to)) { *rip = (greg_t)to; return; }
    }
    /* GPU page tracking (write-protected guest pages) is resolved first. */
    if (gpu_enabled && sig == SIGSEGV && bbgpu_handle_fault(context, info->si_addr)) return;
    /* A speculative guest memory read (runtime_memory.c) failed: resume its recovery point. */
    if ((sig == SIGSEGV || sig == SIGBUS) && runtime_fault_recover) {
        sigjmp_buf *recover = runtime_fault_recover;
        runtime_fault_recover = NULL;
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, sig);
        pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
        siglongjmp(*recover, 1);
    }
    /* The process is terminating: dladdr/snprintf are acceptable here. */
    ucontext_t *uc = context;
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    char line[512];
    Dl_info where;
    if (rip - (uintptr_t)image < 0x10000000)
        snprintf(line, sizeof(line), "Guest fault (signal %d) at guest offset 0x%lx, address %p\n",
                 sig, (unsigned long)(rip - (uintptr_t)image), info->si_addr);
    else if (dladdr((void *)rip, &where) && where.dli_fname)
        snprintf(line, sizeof(line), "Host fault (signal %d) in %s+0x%lx (%s), address %p\n", sig, where.dli_fname,
                 (unsigned long)(rip - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?", info->si_addr);
    else
        snprintf(line, sizeof(line), "Fault (signal %d) at RIP %p, address %p\n", sig, (void *)rip, info->si_addr);
    { ssize_t written_=write(2, line, strlen(line)); (void)written_; }
    if (gpu_enabled) bbgpu_dump_guest_writes(context);
    /* Host call chain (frames with unwind info; guest frames end it). */
    void *frames[32];
    int depth = backtrace(frames, 32);
    for (int i = 2; i < depth; ++i) {
        if (dladdr(frames[i], &where) && where.dli_fname)
            snprintf(line, sizeof(line), "  #%d %s+0x%lx (%s)\n", i, where.dli_fname,
                     (unsigned long)((uintptr_t)frames[i] - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?");
        else
            snprintf(line, sizeof(line), "  #%d %p\n", i, frames[i]);
        ssize_t written_=write(2, line, strlen(line)); (void)written_;
    }
    _exit(128 + sig);
}
#endif
#ifndef _WIN32
/* Watchdog: dump RIP and the rbp frame chain of every thread (guest offsets
 * when inside the image). Reads use process_vm_readv so bad frames cannot fault. */
static uintptr_t exe_base;
static void write_hex(char *out, uint64_t v) {
    const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) out[i] = digits[(v >> (60 - i * 4)) & 15];
}
static void dump_frames(ucontext_t *uc) {
    char line[] = "  tid=0000000000000000 rip=0000000000000000 image-relative=0000000000000000 host-relative=0000000000000000\n";
    uintptr_t rip=(uintptr_t)uc->uc_mcontext.gregs[REG_RIP], rbp=(uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
    uint64_t tid=(uint64_t)gettid();
    /* First argument register: the lock address when a thread waits on a futex. */
    char arg[]="  tid=0000000000000000 rdi=0000000000000000\n";
    write_hex(arg+6,tid); write_hex(arg+27,(uint64_t)uc->uc_mcontext.gregs[REG_RDI]);
    { ssize_t written_=write(2,arg,sizeof(arg)-1); (void)written_; }
    for (int depth=0; depth<24; ++depth) {
        write_hex(line+6,tid); write_hex(line+27,rip); write_hex(line+59,rip-(uintptr_t)image); write_hex(line+90,rip-exe_base);
        { ssize_t written_=write(2,line,sizeof(line)-1); (void)written_; }
        uintptr_t frame[2];
        struct iovec local={frame,sizeof(frame)}, remote={(void *)rbp,sizeof(frame)};
        if (!rbp || process_vm_readv(getpid(),&local,1,&remote,1,0)!=(ssize_t)sizeof(frame)) break;
        if (frame[0]<=rbp) break;
        rbp=frame[0]; rip=frame[1];
    }
}
static void thread_dump(int sig, siginfo_t *info, void *context) { (void)sig; (void)info; dump_frames(context); }
static void watchdog(int sig, siginfo_t *info, void *context) {
    (void)info;
    const char head[]="STOP: watchdog timeout; thread stacks:\n";
    { ssize_t written_=write(2,head,sizeof(head)-1); (void)written_; }
    dump_frames(context);
    int dir=open("/proc/self/task",O_RDONLY|O_DIRECTORY);
    char buffer[4096];
    long n;
    pid_t self=gettid();
    while (dir>=0 && (n=syscall(SYS_getdents64,dir,buffer,sizeof(buffer)))>0)
        for (long at=0; at<n;) {
            struct { uint64_t ino; int64_t off; unsigned short reclen; unsigned char type; char name[]; } *d=(void *)(buffer+at);
            pid_t tid=(pid_t)strtol(d->name,NULL,10);
            if (tid>0 && tid!=self) { syscall(SYS_tgkill,getpid(),tid,SIGUSR2); usleep(20000); }
            at+=d->reclen;
        }
    usleep(100000);
    _exit(128 + sig);
}
#endif
/* param.sfo lookup: string or integer value of key, 0 when absent. */
static int sfo_value(const char *path, const char *key, char *text, size_t text_size, uint32_t *number) {
    FILE *f=fopen(path,"rb");
    if (!f) return 0;
    unsigned char data[65536];
    size_t n=fread(data,1,sizeof(data),f); fclose(f);
    if (n<20 || memcmp(data,"\0PSF",4)) return 0;
    uint32_t keys, values, count;
    memcpy(&keys,data+8,4); memcpy(&values,data+12,4); memcpy(&count,data+16,4);
    for (uint32_t i=0;i<count && 20+i*16+16<=n;++i) {
        const unsigned char *e=data+20+i*16;
        uint16_t key_offset, format; uint32_t length, offset;
        memcpy(&key_offset,e,2); memcpy(&format,e+2,2); memcpy(&length,e+4,4); memcpy(&offset,e+12,4);
        if (keys+key_offset>=n || values+offset+length>n || strcmp((const char *)data+keys+key_offset,key)) continue;
        if (format==0x0404 && number && length>=4) { memcpy(number,data+values+offset,4); return 1; }
        if (text && text_size) {
            size_t copy=length<text_size-1 ? length : text_size-1;
            memcpy(text,data+values+offset,copy); text[copy]=0;
        }
        return 1;
    }
    return 0;
}
static int mapped(Segment *segments, uint64_t count, uint64_t address, uint64_t bytes) {
    for (uint64_t i = 0; i < count; ++i)
        if (address >= segments[i].address && bytes <= segments[i].size &&
            address - segments[i].address <= segments[i].size - bytes) return 1;
    return 0;
}
/* BBPATCH2 (patches.py): the patches' image base, then byte writes at image offsets, applied
 * after relocation. A write may replace a whole base-relative pointer slot (60/90 FPS++ swap
 * function pointers): the patch holds the address at the patches' base, rebased here. */
static void apply_patches(const char *path, Segment *segments, uint64_t ns, const Reloc *relocs, uint64_t nr) {
    FILE *f=fopen(path,"rb");
    char magic[8];
    if (!f || fread(magic,1,8,f)!=8 || memcmp(magic,"BBPATCH2",8)) fail("invalid patch file");
    uint64_t base=read64(f), count=read64(f), bytes=0, rebased=0;
    unsigned char data[4096];
    for (uint64_t i=0;i<count;++i) {
        uint64_t offset=read64(f), length=read64(f);
        if (!length || length>sizeof(data) || !mapped(segments,ns,offset,length) || fread(data,1,length,f)!=length)
            fail("bad patch entry");
        uint64_t slots[sizeof(data)/8]; size_t nslots=0;
        for (uint64_t r=0;r<nr;++r) {
            if (!(relocs[r].target<offset+length && offset<relocs[r].target+8)) continue;
            uint64_t target=relocs[r].target, value;
            if (relocs[r].kind || target<offset || target+8>offset+length) fail("patch overlaps a relocation");
            memcpy(&value,data+(target-offset),8);
            if (value<base || !mapped(segments,ns,value-base,1)) fail("patch writes a pointer outside the image");
            slots[nslots++]=target;
        }
        memcpy(image+offset,data,length);
        for (size_t s=0;s<nslots;++s) {
            uint64_t value;
            memcpy(&value,image+slots[s],8);
            value=(uint64_t)(uintptr_t)image+(value-base);
            memcpy(image+slots[s],&value,8);
        }
        rebased+=nslots;
        bytes+=length;
    }
    if (fgetc(f)!=EOF) fail("trailing data in patch file");
    fclose(f);
    printf("Patches: %" PRIu64 " writes, %" PRIu64 " bytes applied, %" PRIu64 " pointers rebased\n",count,bytes,rebased);
}
/* BB_GUEST_HOOKS="offset:bytes,...,START-END": diagnostic call counters on guest functions.
 * The first `bytes` (>= 5, whole position-independent instructions) at each image offset move
 * to a thunk near the image, which counts the call and keeps its first two arguments; START-END
 * hooks every 16-byte aligned function in that range that begins with a frame-pointer prologue.
 * The counts that changed are printed every 2 s. */
#include <pthread.h>
typedef struct { volatile uint64_t calls, rdi, rsi, rdx, rcx, r8, r15; uint64_t offset, printed; } GuestHook;
static GuestHook *guest_hooks;
static size_t guest_hook_count;
static uint64_t guest_image_size;
/* A pointer argument into the image (or guest memory the tracker knows) shown as text. */
static void print_hook_string(const char *name, uint64_t value) {
    const unsigned char *p=(const unsigned char *)(uintptr_t)value;
    if (value<(uint64_t)(uintptr_t)image || value>=(uint64_t)(uintptr_t)image+guest_image_size-64) return;
    char text[65]; size_t n=0;
    while (n<64 && p[n]>=32 && p[n]<127) { text[n]=(char)p[n]; ++n; }
    text[n]=0;
    if (n>=3) printf("    %s -> \"%s\"\n",name,text);
}
static void *report_guest_hooks(void *unused) {
    (void)unused;
    for (;;) {
#ifdef _WIN32
        Sleep(2000);
#else
        sleep(2);
#endif
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC,&now);
        printf("Hooks at %.1f s\n",(double)now.tv_sec+now.tv_nsec/1e9);
        for (size_t i=0;i<guest_hook_count;++i) {
            GuestHook *h=&guest_hooks[i];
            uint64_t calls=h->calls;
            if (calls==h->printed) continue;
            printf("Hook %#" PRIx64 ": %" PRIu64 " calls (+%" PRIu64 ", last rdi %#" PRIx64 " rsi %#" PRIx64 " rdx %#" PRIx64
                   " rcx %#" PRIx64 " r8 %#" PRIx64 " r15 %#" PRIx64 ")\n",h->offset,calls,calls-h->printed,(uint64_t)h->rdi,
                   (uint64_t)h->rsi,(uint64_t)h->rdx,(uint64_t)h->rcx,(uint64_t)h->r8,(uint64_t)h->r15);
            h->printed=calls;
            print_hook_string("rdi",h->rdi); print_hook_string("rsi",h->rsi);
            print_hook_string("rdx",h->rdx); print_hook_string("rcx",h->rcx);
        }
        fflush(stdout);
    }
    return NULL;
}
/* BB_HOOK_DUMP=<hook offset>:<bytes>:<file>: every 20 ms the memory at the hook's last rdi
 * (an object) is appended to <file> as [double time][bytes] records (finding fields that follow
 * a value, e.g. a camera angle). */
static void *dump_hook_object(void *unused) {
    (void)unused;
    const char *spec=getenv("BB_HOOK_DUMP");
    char *end;
    const uint64_t offset=strtoull(spec,&end,0);
    const size_t bytes=*end==':' ? (size_t)strtoull(end+1,&end,0) : 0;
    FILE *f=*end==':' ? fopen(end+1,"wb") : NULL;
    GuestHook *h=NULL;
    for (size_t i=0;i<guest_hook_count;++i) if (guest_hooks[i].offset==offset) h=&guest_hooks[i];
    if (!f || !h || !bytes) { printf("BB_HOOK_DUMP: bad specification\n"); return NULL; }
    unsigned char *copy=malloc(bytes);
    const uint64_t before=getenv("BB_HOOK_DUMP_BEFORE") ? strtoull(getenv("BB_HOOK_DUMP_BEFORE"),NULL,0) : 0;
    for (;;) {
#ifdef _WIN32
        Sleep(50);
#else
        usleep(50000);
#endif
        const uint64_t object=h->rdi ? h->rdi-before : 0;
        if (!object) continue;
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery((const void *)(uintptr_t)object,&info,sizeof(info)) || info.State!=MEM_COMMIT ||
            (uint64_t)(uintptr_t)info.BaseAddress+info.RegionSize<object+bytes) continue;
#endif
        memcpy(copy,(const void *)(uintptr_t)object,bytes);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC,&now);
        const double t=(double)now.tv_sec+now.tv_nsec/1e9;
        fwrite(&t,sizeof(t),1,f);
        fwrite(copy,1,bytes,f);
        fflush(f);
    }
    return NULL;
}
/* Bytes of whole instructions (>= 5) a frame-pointer prologue at `f` can move, 0 if unknown. */
static size_t prologue_bytes(const unsigned char *f) {
    if (memcmp(f,"\x55\x48\x89\xe5",4)) return 0;
    if (f[4]==0x41 && f[5]>=0x50 && f[5]<=0x57) return 6;
    if (f[4]>=0x50 && f[4]<=0x57) return 5;
    if (f[4]==0x48 && f[5]==0x83 && f[6]==0xec) return 8;
    if (f[4]==0x48 && f[5]==0x81 && f[6]==0xec) return 11;
    return 0;
}
static void install_guest_hooks(Segment *segments, uint64_t ns) {
    const char *spec=getenv("BB_GUEST_HOOKS");
    if (!spec || !*spec) return;
    enum { MAX_HOOKS=16384, THUNK=80 };
    guest_hooks=calloc(MAX_HOOKS,sizeof(*guest_hooks));
    uint64_t end_of_image=0;
    for (uint64_t s=0;s<ns;++s) if (segments[s].address+segments[s].size>end_of_image) end_of_image=segments[s].address+segments[s].size;
    guest_image_size=end_of_image;
    unsigned char *thunks=NULL;
#ifdef _WIN32
    /* rel32 jumps: the thunks within 2 GiB of the image. */
    uint64_t base=((uint64_t)(uintptr_t)image+end_of_image+0xffff)&~(uint64_t)0xffff;
    for (uint64_t step=0;!thunks && step<(1900ull<<20);step+=1u<<16) {
        thunks=VirtualAlloc((void *)(uintptr_t)(base+step),(size_t)MAX_HOOKS*THUNK,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
        if (!thunks && (uint64_t)(uintptr_t)image>step+(2u<<20))
            thunks=VirtualAlloc((void *)(uintptr_t)(((uint64_t)(uintptr_t)image-step-(2u<<20))&~(uint64_t)0xffff),
                                (size_t)MAX_HOOKS*THUNK,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
    }
#endif
    if (!thunks) fail("BB_GUEST_HOOKS: no thunk memory near the image");
    for (const char *p=spec;*p;) {
        char *end;
        uint64_t first=strtoull(p,&end,0), last=first, n=0;
        if (*end==':') n=strtoull(end+1,&end,0);
        else if (*end=='-') last=strtoull(end+1,&end,0);
        else fail("bad BB_GUEST_HOOKS entry");
        if (*end && *end!=',') fail("bad BB_GUEST_HOOKS entry");
        p=*end==',' ? end+1 : end;
        for (uint64_t offset=first;offset<=last;offset+=first==last ? 1 : 16) {
            if (!mapped(segments,ns,offset,16)) { if (first==last) fail("bad BB_GUEST_HOOKS entry"); continue; }
            unsigned char *f=image+offset;
            size_t moved=first==last ? (size_t)n : prologue_bytes(f);
            if (first!=last && !moved) continue;
            if (moved<5 || moved>16 || guest_hook_count==MAX_HOOKS) fail("bad BB_GUEST_HOOKS entry");
            GuestHook *h=&guest_hooks[guest_hook_count];
            unsigned char *t=thunks+guest_hook_count*THUNK;
            ++guest_hook_count;
            h->offset=offset;
            uintptr_t slot=(uintptr_t)h;
            size_t k=0;
            t[k++]=0x50;                                                /* push rax */
            t[k++]=0x48; t[k++]=0xb8; memcpy(t+k,&slot,8); k+=8;        /* movabs rax, hook */
            t[k++]=0xf0; t[k++]=0x48; t[k++]=0xff; t[k++]=0x00;         /* lock inc qword [rax] */
            t[k++]=0x48; t[k++]=0x89; t[k++]=0x78; t[k++]=0x08;         /* mov [rax+8], rdi */
            t[k++]=0x48; t[k++]=0x89; t[k++]=0x70; t[k++]=0x10;         /* mov [rax+16], rsi */
            t[k++]=0x48; t[k++]=0x89; t[k++]=0x50; t[k++]=0x18;         /* mov [rax+24], rdx */
            t[k++]=0x48; t[k++]=0x89; t[k++]=0x48; t[k++]=0x20;         /* mov [rax+32], rcx */
            t[k++]=0x4c; t[k++]=0x89; t[k++]=0x40; t[k++]=0x28;         /* mov [rax+40], r8 */
            t[k++]=0x4c; t[k++]=0x89; t[k++]=0x78; t[k++]=0x30;         /* mov [rax+48], r15 */
            t[k++]=0x58;                                                /* pop rax */
            memcpy(t+k,f,moved); k+=moved;                              /* the moved instructions */
            int32_t back=(int32_t)((int64_t)(uintptr_t)(f+moved)-(int64_t)(uintptr_t)(t+k+5));
            t[k++]=0xe9; memcpy(t+k,&back,4); k+=4;                     /* jmp offset+moved */
            int32_t to=(int32_t)((int64_t)(uintptr_t)t-(int64_t)(uintptr_t)(f+5));
            f[0]=0xe9; memcpy(f+1,&to,4); memset(f+5,0x90,moved-5);
        }
    }
    printf("Hooks: %zu guest functions counted\n",guest_hook_count);
    pthread_t thread;
    pthread_create(&thread,NULL,report_guest_hooks,NULL);
    if (getenv("BB_HOOK_DUMP")) pthread_create(&thread,NULL,dump_hook_object,NULL);
}
/* Game callbacks (runtime_guest_callbacks: mouse camera): a guest function whose code matches
 * the expected bytes calls a host function first, with rdi, rsi, the image base and r14 (Microsoft
 * x64 convention on every host). The thunk keeps the guest's registers and flags, so it also
 * works inside a function. */
static unsigned char *near_image_memory(size_t size) {
    unsigned char *memory=NULL;
#ifdef _WIN32
    /* rel32 jumps: within 2 GiB of the image. */
    uint64_t end_of_image=round_page(guest_image_size ? guest_image_size : 1);
    uint64_t base=((uint64_t)(uintptr_t)image+end_of_image+(32u<<20)+0xffff)&~(uint64_t)0xffff;
    for (uint64_t step=0;!memory && step<(1900ull<<20);step+=1u<<16) {
        memory=VirtualAlloc((void *)(uintptr_t)(base+step),size,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
        if (!memory && (uint64_t)(uintptr_t)image>step+(2u<<20))
            memory=VirtualAlloc((void *)(uintptr_t)(((uint64_t)(uintptr_t)image-step-(2u<<20))&~(uint64_t)0xffff),
                                size,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
    }
#else
    (void)size;
#endif
    return memory;
}
/* Finds `pattern` (hex bytes, "??" = any byte) in the executable segments: returns the number of
 * matches and the first one (an image offset) in *found; the pattern length goes to *length. */
/* "@<hex offset> <bytes>": the bytes checked at that offset only (one release's known address, for code whose first
 * bytes are not unique in the image); a plain pattern is searched for in the whole code. */
static size_t find_pattern(Segment *segments, uint64_t ns, const char *pattern, uint64_t *found, size_t *length) {
    unsigned char bytes[256], mask[256];
    size_t n=0, matches=0, first=0;
    uint64_t at=0;
    int fixed=0;
    if (pattern[0]=='@') {
        char *end;
        at=strtoull(pattern+1,&end,16);
        if (*end!=' ') return 0;
        pattern=end;
        fixed=1;
    }
    for (const char *p=pattern;*p;) {
        if (*p==' ') { ++p; continue; }
        if (n==sizeof(bytes) || !p[1]) return 0;
        if (p[0]=='?' && p[1]=='?') { bytes[n]=0; mask[n++]=0; p+=2; continue; }
        char pair[3]={p[0],p[1],0}, *end;
        bytes[n]=(unsigned char)strtol(pair,&end,16);
        if (*end) return 0;
        mask[n++]=1; p+=2;
    }
    *length=n;
    while (first<n && !mask[first]) ++first;
    if (first==n) return 0;
    if (fixed) {
        for (uint64_t s=0;s<ns;++s) {
            if (!(segments[s].flags&1) || at<segments[s].address || at+n>segments[s].address+segments[s].size) continue;
            size_t k=0;
            while (k<n && (!mask[k] || image[at+k]==bytes[k])) ++k;
            if (k==n) { *found=at; return 1; }
        }
        return 0;
    }
    for (uint64_t s=0;s<ns;++s) {
        if (!(segments[s].flags&1) || segments[s].size<n) continue;
        const unsigned char *code=image+segments[s].address;
        for (uint64_t i=0;i+n<=segments[s].size;++i) {
            if (code[i+first]!=bytes[first]) continue;
            size_t k=0;
            while (k<n && (!mask[k] || code[i+k]==bytes[k])) ++k;
            if (k==n && !matches++) *found=segments[s].address+i;
        }
    }
    return matches;
}
/* A thunk inside a guest function that calls host code keeps all of ymm0-15 whole: under the Microsoft x64
 * convention every upper half may change across a call (a vzeroupper in host code clears them all), while the guest
 * may hold 256-bit values in any of them there (the game's job worker loop moves ymm data). vmovdqu [rsp+base+32x],
 * ymmx (store) or back (load); 16 x 9 bytes. Mevlock 14ede4fd (review guest_patches A2). */
static size_t emit_ymm_spill(unsigned char *t, uint32_t base, int store) {
    size_t k=0;
    for (int x=0;x<16;++x) {
        const uint32_t disp=base+32u*(uint32_t)x;
        t[k++]=0xc5; t[k++]=x<8 ? 0xfe : 0x7e; t[k++]=store ? 0x7f : 0x6f; t[k++]=(unsigned char)(0x84|(x&7)<<3); t[k++]=0x24;
        memcpy(t+k,&disp,4); k+=4;
    }
    return k;
}
/* A callback thunk for the whole instructions (`moved` bytes, at least 5, position independent) at f: the guest's
 * registers and ymm0-15 kept, callback(rdi, rsi, image, r14, regs) called (Microsoft ABI), the moved instructions
 * run, back after them; f becomes a jmp to it. At most 512 bytes at t; returns the size. */
static size_t emit_callback_thunk(unsigned char *t, unsigned char *f, size_t moved, const void *callback) {
    size_t k=0;
    /* lea rsp, [rsp-0x80] (a hook inside a leaf function must not touch the 128 bytes below rsp it
     * keeps locals in; after drakolordx7 / Mevlock); pushfq; push rax rcx rdx r8-r11 rbx r12 r13 r15
     * (the RuntimeGuestRegs block); mov rbx, rsp; and rsp, -16; sub rsp, 0x230 (shadow space, the
     * fifth argument, ymm0-15 whole at +0x30): works at a function's start and inside it */
    static const unsigned char save[]={0x48,0x8d,0x64,0x24,0x80,
                                       0x9c,0x50,0x51,0x52,0x41,0x50,0x41,0x51,0x41,0x52,0x41,0x53,0x53,
                                       0x41,0x54,0x41,0x55,0x41,0x57,
                                       0x48,0x89,0xe3,0x48,0x83,0xe4,0xf0,0x48,0x81,0xec,0x30,0x02,0x00,0x00};
    memcpy(t+k,save,sizeof(save)); k+=sizeof(save);
    k+=emit_ymm_spill(t+k,0x30,1);
    t[k++]=0x48; t[k++]=0x89; t[k++]=0xf9;                      /* mov rcx, rdi */
    t[k++]=0x48; t[k++]=0x89; t[k++]=0xf2;                      /* mov rdx, rsi */
    const uintptr_t base=(uintptr_t)image, host=(uintptr_t)callback;
    t[k++]=0x49; t[k++]=0xb8; memcpy(t+k,&base,8); k+=8;        /* movabs r8, image */
    t[k++]=0x4d; t[k++]=0x89; t[k++]=0xf1;                      /* mov r9, r14 */
    t[k++]=0x48; t[k++]=0x89; t[k++]=0x5c; t[k++]=0x24; t[k++]=0x20; /* mov [rsp+0x20], rbx (regs) */
    t[k++]=0x48; t[k++]=0xb8; memcpy(t+k,&host,8); k+=8;        /* movabs rax, callback */
    t[k++]=0xff; t[k++]=0xd0;                                   /* call rax */
    k+=emit_ymm_spill(t+k,0x30,0);
    /* mov rsp, rbx; pop r15 r13 r12 rbx r11-r8 rdx rcx rax; popfq; lea rsp, [rsp+0x80] */
    static const unsigned char restore[]={0x48,0x89,0xdc,0x41,0x5f,0x41,0x5d,0x41,0x5c,0x5b,
                                          0x41,0x5b,0x41,0x5a,0x41,0x59,0x41,0x58,0x5a,0x59,0x58,0x9d,
                                          0x48,0x8d,0xa4,0x24,0x80,0x00,0x00,0x00};
    memcpy(t+k,restore,sizeof(restore)); k+=sizeof(restore);
    memcpy(t+k,f,moved); k+=moved;                       /* the moved instructions */
    int32_t back=(int32_t)((int64_t)(uintptr_t)(f+moved)-(int64_t)(uintptr_t)(t+k+5));
    t[k++]=0xe9; memcpy(t+k,&back,4); k+=4;
    int32_t to=(int32_t)((int64_t)(uintptr_t)t-(int64_t)(uintptr_t)(f+5));
    f[0]=0xe9; memcpy(f+1,&to,4); memset(f+5,0x90,moved-5);
    return k;
}
/* The same for a hook outside the callback table, from its own near-image memory. */
static int callback_thunk(unsigned char *f, size_t moved, const void *callback) {
    static unsigned char *pool;
    static size_t used;
    if (!pool || used+512>4096) { pool=near_image_memory(4096); used=0; if (!pool) return 0; }
    used+=(emit_callback_thunk(pool+used,f,moved,callback)+15)&~(size_t)15;
    return 1;
}
static void install_game_callbacks(Segment *segments, uint64_t ns, uint64_t image_size) {
    size_t count=0;
    const RuntimeGuestCallback *callbacks=runtime_guest_callbacks(&count);
    unsigned char *thunks=NULL;
    size_t used=0;
    /* Sized from the table, so no entry is dropped for room (a fixed 32 used to cut the table's end
     * without a word, and 8 KiB of thunks about 25 hooks). */
    const size_t thunk_bytes=(count ? count : 1)*512;
    uint8_t installed[count ? count : 1];
    uint64_t hook_offsets[count ? count : 1]; size_t hooks_done=0;
    memset(installed,0,sizeof(installed));
    guest_image_size=image_size;
    /* A/B tests: BB_CALLBACKS=0 installs none, BB_CALLBACKS_SKIP=<text> none whose name contains the text */
    const char *off=getenv("BB_CALLBACKS"), *skip=getenv("BB_CALLBACKS_SKIP");
    if (off && off[0]=='0') { printf("Callbacks: disabled (BB_CALLBACKS=0)\n"); return; }
    for (size_t i=0;i<count;++i) {
        const RuntimeGuestCallback *c=&callbacks[i];
        if (skip && *skip && strstr(c->name,skip)) continue;
        uint64_t found=0;
        size_t length=0, matches=find_pattern(segments,ns,c->pattern,&found,&length);
        if (matches>1) { printf("Callbacks: %s: %zu matches, not installed\n",c->name,matches); continue; }
        if (!matches) continue;
        const uint64_t offset=found+c->skip;
        int hooked=0;
        for (size_t j=0;j<hooks_done;++j) if (hook_offsets[j]==offset) hooked=1;
        if (hooked) continue;                                          /* an earlier entry took this site */
        hook_offsets[hooks_done++]=offset;
        if (!c->callback) {
            memcpy(image+offset,c->patch,c->moved);
            installed[i]=1;
            printf("Callbacks: %s at %#" PRIx64 " (patch)\n",c->name,offset);
            continue;
        }
        if (!thunks && !(thunks=near_image_memory(thunk_bytes))) {
            printf("Callbacks: no thunk memory near the image: %s and the ones after it not installed\n",c->name);
            return;
        }
        if (used+512>thunk_bytes) { printf("Callbacks: thunk memory full at %s, the rest not installed\n",c->name); break; }
        used+=(emit_callback_thunk(thunks+used,image+offset,c->moved,(const void *)c->callback)+15)&~(size_t)15;
        installed[i]=1;
        printf("Callbacks: %s at %#" PRIx64 "\n",c->name,offset);
    }
    /* Names start with the game ("U2 ..."): a callback missing from a game whose other callbacks
     * attached is reported; callbacks of the other games are not. */
    int any=0;
    for (size_t i=0;i<count;++i) {
        int seen=0, ok=0, group=0;
        const size_t game=strcspn(callbacks[i].name," ");
        for (size_t j=0;j<count;++j) {
            if (!strcmp(callbacks[j].name,callbacks[i].name)) { if (j<i) seen=1; if (installed[j]) ok=1; }
            if (installed[j] && !strncmp(callbacks[j].name,callbacks[i].name,game+1)) group=1;
        }
        any|=ok;
        if (!seen && !ok && group) printf("Callbacks: %s not found\n",callbacks[i].name);
    }
    if (!any) printf("Callbacks: none of the known camera and pad code was found (unknown build?)\n");
}
/* Naughty Dog's string interner (corelib/memory) hashes a string and copies it into a 3 MiB
 * arena. A garbage pointer can make strlen return millions of bytes: FUN_00450890 then asks
 * FUN_004536e0 for that much, gets OOM, and PostAllocate asserts (read ffffffffffffffff).
 * Hook the five whole instructions after strlen (found by pattern: the same interner code in U1,
 * U2 and U3, one match each in the EU 1.00 executables):
 *     test eax,eax ; je skip ; inc eax
 * and clamp implausible lengths (>1 MiB) to zero *before* the inc, so the game takes its own
 * zero-length path. No allocation, no assert; the hash (return value) is unchanged. */
static int32_t patch_rel32(uintptr_t from, uintptr_t to) {
    return (int32_t)((int64_t)(uintptr_t)to-(int64_t)(uintptr_t)from);
}
static void patch_intern_string_length(Segment *segments, uint64_t ns) {
    static const char pattern[] =
        "4c 89 f7 e8 ?? ?? ?? ?? 85 c0 74 ?? ff c0 48 8d 3d ?? ?? ?? ??";
    uint64_t found=0;
    size_t length=0;
    if (find_pattern(segments,ns,pattern,&found,&length)!=1) return;
    uint64_t site=found+8; /* the `test eax,eax` immediately after strlen */
    unsigned char *f=image+site;
    int8_t rel;
    memcpy(&rel,f+3,1);
    uintptr_t skip_target=(uintptr_t)(f+4+rel); /* the game's existing no-copy branch */
    uintptr_t back=(uintptr_t)(f+6);            /* after `inc eax` */
    unsigned char *t=near_image_memory(128);
    if (!t) return;
    /* test; je Lskip; cmp eax,1MiB; ja Lclamp; inc eax; jmp back;
     * Lclamp: xor eax,eax; jmp Lskip; Lskip: jmp skip_target */
    t[0]=0x85; t[1]=0xc0;
    t[2]=0x0f; t[3]=0x84; int32_t d=patch_rel32((uintptr_t)(t+8),(uintptr_t)(t+33)); memcpy(t+4,&d,4);
    t[8]=0x3d; uint32_t max=0x00100000u; memcpy(t+9,&max,4);
    t[13]=0x0f; t[14]=0x87; d=patch_rel32((uintptr_t)(t+19),(uintptr_t)(t+26)); memcpy(t+15,&d,4);
    t[19]=0xff; t[20]=0xc0;
    t[21]=0xe9; d=patch_rel32((uintptr_t)(t+26),back); memcpy(t+22,&d,4);
    t[26]=0x31; t[27]=0xc0;
    t[28]=0xe9; d=patch_rel32((uintptr_t)(t+33),(uintptr_t)(t+33)); memcpy(t+29,&d,4);
    t[33]=0xe9; d=patch_rel32((uintptr_t)(t+38),skip_target); memcpy(t+34,&d,4);
    f[0]=0xe9; d=patch_rel32((uintptr_t)(f+5),(uintptr_t)t); memcpy(f+1,&d,4);
    printf("Callbacks: string intern length clamp at %#" PRIx64 "\n",site);
}
/* Naughty Dog's FrameBegin (ndlib/render/fg-draw-mgr.cpp) asserts that the frame it recycles,
 * three back, has its GPU end-of-pipe tick (set by the game's EOP interrupt handler). It never
 * waits: on PS4 the GPU always keeps up. Here the GPU side can fall behind (shaders building on a
 * first run, an upscaler starting) and the game stopped right after U1's first cutscene. The
 * assertion's branch is found through its message, in any version of the three games, and the
 * failed check now waits (pause, check again) instead. */
static void patch_eop_tick_wait(uint64_t image_size) {
    static const char message[]="GetRenderFrameParams(frameToFreeInstancesFor)->m_gfxEopTick";
    unsigned char *text=NULL;
    for (uint64_t i=0;i+sizeof(message)<=image_size;++i)
        if (image[i]=='G' && !memcmp(image+i,message,sizeof(message))) { text=image+i; break; }
    if (!text) return;
    int patched=0;
    for (uint64_t at=0;at+7<=image_size;++at) {
        /* lea reg, [rip+rel32] -> the message (REX.W, any register) */
        if ((image[at]&0xfb)!=0x48 || image[at+1]!=0x8d || (image[at+2]&0xc7)!=0x05) continue;
        int32_t rel; memcpy(&rel,image+at+3,4);
        if (image+at+7+rel!=text) continue;
        /* The assertion path ends in the int 0x41 shortly after the message is loaded. */
        unsigned char *trap=NULL;
        for (unsigned char *q=image+at+7;q<image+at+0x80 && q+2<=image+image_size;++q)
            if (q[0]==0xcd && q[1]==0x41) { trap=q; break; }
        if (!trap) continue;
        /* Up to 0x100 bytes before the trap: cmp qword [base(+index*scale)+disp8/32], 0 (REX.W 83 /7,
         * mod 01/10, with or without SIB: 1.00 has [rax+0xa08], US 1.02 [rax+rcx+0xa08]), then a short or
         * near jne past the trap (the assertion is the fall-through) or je to the assertion. The assertion
         * path is dead code ending in the trap; its first 7 bytes become pause; jmp back to the cmp. */
        for (unsigned char *c=trap-2;c>image && trap-c<=0x100;--c) {
            if ((c[0]&0xf8)!=0x48 || c[1]!=0x83 || ((c[2]>>3)&7)!=7) continue;
            const int mod=c[2]>>6, sib=(c[2]&7)==4;
            if (mod!=1 && mod!=2) continue;
            const int length=3+sib+(mod==2 ? 4 : 1);
            if (c[length]!=0x00) continue;
            unsigned char *j=c+length+1, *target, *after;
            int jne;
            if (j[0]==0x75 || j[0]==0x74) { target=j+2+(int8_t)j[1]; after=j+2; jne=j[0]==0x75; }
            else if (j[0]==0x0f && (j[1]==0x85 || j[1]==0x84)) {
                int32_t d; memcpy(&d,j+2,4); target=j+6+d; after=j+6; jne=j[1]==0x85;
            } else continue;
            unsigned char *path=jne ? after : target;
            if (jne ? target<=trap : target<=c) continue;
            if (path<c || path+7>trap+2) continue;
            const int32_t back=(int32_t)(c-(path+7));
            path[0]=0xf3; path[1]=0x90; path[2]=0xe9; memcpy(path+3,&back,4);
            printf("Frame pacing: the EOP tick check at %#" PRIx64 " waits for the GPU\n",(uint64_t)(c-image));
            ++patched;
            break;
        }
    }
    if (!patched) printf("Frame pacing: EOP tick check not found\n");
}
/* The single offset in the image where a byte pattern ("4d8d7001 74??", ?? = any byte) occurs,
 * else -1 (none or several). */
static int64_t find_unique_pattern(uint64_t image_size, const char *pattern) {
    unsigned char bytes[64], mask[64];
    size_t n=0;
    for (const char *p=pattern;*p && n<sizeof(bytes);) {
        if (*p==' ') { ++p; continue; }
        mask[n]=p[0]!='?';
        bytes[n]=mask[n] ? (unsigned char)strtoul((char[]){p[0],p[1],0},NULL,16) : 0;
        ++n;
        p+=2;
    }
    int64_t found=-1;
    for (uint64_t at=0;at+n<=image_size;++at) {
        if (image[at]!=bytes[0]) continue;
        size_t i=1;
        while (i<n && (!mask[i] || image[at+i]==bytes[i])) ++i;
        if (i<n) continue;
        if (found>=0) return -1;
        found=(int64_t)at;
    }
    return found;
}
/* Uncharted 1 (EU and US 1.02): the rigid-body integrator holds still any body slower than "Sticky Speed
 * (nothing-moves speed)" or "Sticky Omega (nothing-rotates omega)", both 0.1 (EU 0x988674 / 0x988670, the game's own
 * names). A body at rest gains g*dt per step: 0.16 m/s at 60 FPS gets it moving, 0.07 m/s at 144 FPS does not, so
 * above 60 FPS bodies that should tip or drop off a ledge stay put and fall asleep (jet ski river barrels hanging in
 * mid-air). The world step (EU 0x235350, dt in xmm0) scales both thresholds by min(1, 60*dt), so every step behaves
 * as at 60 FPS. BB_U1_STICKY=0 keeps the game's values.
 * The same step also scales "Max Stop Frames" (10) and "Max Crawl Frames" (30): a body that stays that slow for that many
 * steps comes to rest (step counters at body+0x136 / +0x138), 0.17 s / 0.5 s at 60 FPS but 0.07 s / 0.21 s at 144, so
 * objects and ragdolls settled early. They become N / min(1, 60*dt) steps, the same time at any rate. BB_U1_SETTLE=0:
 * the game's counts. */
static float *u1_sticky_omega, *u1_sticky_speed, u1_sticky_omega0, u1_sticky_speed0;
static uint32_t *u1_settle_stop, *u1_settle_crawl, u1_settle_stop0, u1_settle_crawl0;
/* "Artificial Damping V" / "W" (0.9998) multiply the velocities every step: 0.9998^(60*dt) per step is the 60 FPS loss
 * per second at any rate. BB_U1_DAMPING=0: the game's factors. */
static float *u1_damp_v, *u1_damp_w, u1_damp_v0, u1_damp_w0;
static ABI void u1_sticky_step(float dt) {
    if (!(dt>0.0f)) return;
    const float scale=dt*60.0f<1.0f ? dt*60.0f : 1.0f;
    if (u1_sticky_omega) {
        *u1_sticky_omega=u1_sticky_omega0*scale;
        *u1_sticky_speed=u1_sticky_speed0*scale;
    }
    if (u1_settle_stop) {
        *u1_settle_stop=(uint32_t)((float)u1_settle_stop0/scale+0.5f);
        *u1_settle_crawl=(uint32_t)((float)u1_settle_crawl0/scale+0.5f);
    }
    if (u1_damp_w) {
        *u1_damp_v=powf(u1_damp_v0,scale);
        *u1_damp_w=powf(u1_damp_w0,scale);
    }
}
static void patch_u1_sticky(uint64_t image_size) {
    const char *env=getenv("BB_U1_STICKY"), *settle_env=getenv("BB_U1_SETTLE"), *damping_env=getenv("BB_U1_DAMPING");
    const int sticky=!(env && env[0]=='0'), settle=!(settle_env && settle_env[0]=='0'),
              damping=!(damping_env && damping_env[0]=='0');
    if (!sticky && !settle && !damping) return;
    /* push rbp; mov rbp,rsp; push r14 | push rbx; sub rsp,0x10; mov r14,rsi; vmovss [rbp-0x14],xmm0; mov rbx,rdi;
     * mov dword [rbx+0x14eb4],0 */
    const int64_t at=find_unique_pattern(image_size,"554889e5 4156 53 4883ec10 4989f6 c5fa1145ec 4889fb c783b44e010000000000");
    if (at<0) return; /* not Uncharted 1 */
    /* the integrator's tests: vaddss; lea rax,[omega]; vucomiss xmm0,[rax]; jae; mov qword [r15],0 and
     * vmulss xmm3,xmm3,xmm3; vmulss xmm2,xmm2,xmm3; lea rax,[speed]; vmovss xmm3,[rax]; vmulss xmm3,xmm3,xmm3 */
    const int64_t o=find_unique_pattern(image_size,"c5f258c0 488d05???????? c5f82e00 73?? 49c70700000000");
    const int64_t v=find_unique_pattern(image_size,"c5e259db c5ea59d3 488d05???????? c5fa1018 c5e259db");
    /* the settle test: movzx eax,word [rcx+0x136]; lea rdx,[stop]; cmp eax,[rdx]; ja; movzx eax,word [rcx+0x138];
     * lea rcx,[crawl]; cmp eax,[rcx]; ja (EU 0x1c7b63, US 0x1c80d3) */
    const int64_t c=find_unique_pattern(image_size,"0fb78136010000 488d15???????? 3b02 77?? 0fb78138010000 488d0d???????? 3b01 77");
    /* the artificial damping: vmovss xmm4,[rbp-0x2c]; lea rsi,[W]; vmulss xmm2,xmm4,[rsi] (EU 0x1c1e20, US 0x1c2390)
     * and lea rsi,[V]; vmulss xmm2,xmm4,[rsi]; vmulss xmm0,xmm0,xmm2 (EU 0x1c1e50, US 0x1c23c0) */
    const int64_t dw=find_unique_pattern(image_size,"c5fa1065d4 488d35???????? c5da5916");
    const int64_t dv=find_unique_pattern(image_size,"488d35???????? c5da5916 c5fa59c2");
    unsigned char *t=near_image_memory(512);
    int32_t d;
    if (damping && dw>=0 && dv>=0) {
        memcpy(&d,image+dw+8,4); u1_damp_w=(float *)(image+dw+12+d);
        memcpy(&d,image+dv+3,4); u1_damp_v=(float *)(image+dv+7+d);
        u1_damp_w0=*u1_damp_w; u1_damp_v0=*u1_damp_v;
        if (!(u1_damp_w0>0.9f && u1_damp_w0<=1.0f && u1_damp_v0>0.9f && u1_damp_v0<=1.0f)) u1_damp_w=NULL;
    }
    if (damping && !u1_damp_w) printf("U1 physics: artificial damping not found, not scaled\n");
    if (sticky && o>=0 && v>=0) {
        memcpy(&d,image+o+7,4); u1_sticky_omega=(float *)(image+o+11+d);
        memcpy(&d,image+v+11,4); u1_sticky_speed=(float *)(image+v+15+d);
        u1_sticky_omega0=*u1_sticky_omega; u1_sticky_speed0=*u1_sticky_speed;
    } else if (sticky) {
        printf("U1 physics: sticky thresholds not found, not scaled\n");
    }
    if (settle && c>=0) {
        memcpy(&d,image+c+10,4); u1_settle_stop=(uint32_t *)(image+c+14+d);
        memcpy(&d,image+c+28,4); u1_settle_crawl=(uint32_t *)(image+c+32+d);
        u1_settle_stop0=*u1_settle_stop; u1_settle_crawl0=*u1_settle_crawl;
        if (!u1_settle_stop0 || !u1_settle_crawl0 || u1_settle_stop0>1000 || u1_settle_crawl0>1000) u1_settle_stop=NULL;
    }
    if (settle && !u1_settle_stop) printf("U1 physics: settle frame counts not found, not scaled\n");
    if ((!u1_sticky_omega && !u1_settle_stop && !u1_damp_w) || !t) return;
    unsigned char *p=image+at;
    size_t k=0;
    static const unsigned char save[]={0x57,0x56,0x50,0x51,0x52,0x41,0x50,0x41,0x51,0x41,0x52,0x41,0x53}; /* push rdi rsi rax rcx rdx r8-r11 */
    memcpy(t+k,save,sizeof(save)); k+=sizeof(save);
    /* The world step's float arguments (dt in xmm0, read right after the prologue) and every other XMM register are
     * live here and caller-saved for u1_sticky_step: sub rsp,0x100; movdqu [rsp+16*n],xmmN for N = 0..15 (13 pushes
     * on the entry's rsp-8 leave rsp 16-byte aligned). */
    static const unsigned char sub_rsp[]={0x48,0x81,0xec,0x00,0x01,0x00,0x00}, add_rsp[]={0x48,0x81,0xc4,0x00,0x01,0x00,0x00};
    memcpy(t+k,sub_rsp,sizeof(sub_rsp)); k+=sizeof(sub_rsp);
    for (int n=0;n<16;++n) {
        const int32_t disp=n*16;
        t[k++]=0xf3; if (n>=8) t[k++]=0x44; t[k++]=0x0f; t[k++]=0x7f;  /* movdqu [rsp+disp32], xmmN */
        t[k++]=(unsigned char)(0x84|((n&7)<<3)); t[k++]=0x24; memcpy(t+k,&disp,4); k+=4;
    }
    const uintptr_t host=(uintptr_t)u1_sticky_step;
    t[k++]=0x48; t[k++]=0xb8; memcpy(t+k,&host,8); k+=8; /* movabs rax, u1_sticky_step */
    t[k++]=0xff; t[k++]=0xd0;                            /* call rax: u1_sticky_step(xmm0) */
    for (int n=0;n<16;++n) {
        const int32_t disp=n*16;
        t[k++]=0xf3; if (n>=8) t[k++]=0x44; t[k++]=0x0f; t[k++]=0x6f;  /* movdqu xmmN, [rsp+disp32] */
        t[k++]=(unsigned char)(0x84|((n&7)<<3)); t[k++]=0x24; memcpy(t+k,&disp,4); k+=4;
    }
    memcpy(t+k,add_rsp,sizeof(add_rsp)); k+=sizeof(add_rsp);
    static const unsigned char restore[]={0x41,0x5b,0x41,0x5a,0x41,0x59,0x41,0x58,0x5a,0x59,0x58,0x5e,0x5f};
    memcpy(t+k,restore,sizeof(restore)); k+=sizeof(restore);
    memcpy(t+k,p,6); k+=6;                               /* push rbp; mov rbp,rsp; push r14 */
    const uint64_t back=(uint64_t)(uintptr_t)(p+6);
    t[k++]=0xff; t[k++]=0x25; memset(t+k,0,4); k+=4; memcpy(t+k,&back,8); k+=8; /* jmp [rip]: p+6 */
    const int32_t to=(int32_t)((int64_t)(uintptr_t)t-(int64_t)(uintptr_t)(p+5));
    p[0]=0xe9; memcpy(p+1,&to,4); p[5]=0x90;
    if (u1_sticky_omega)
        printf("U1 physics: sticky speed %.3f and omega %.3f scale with the step (world step %#" PRIx64 ")\n",
               u1_sticky_speed0,u1_sticky_omega0,(uint64_t)at);
    if (u1_settle_stop)
        printf("U1 physics: bodies settle after %u / %u steps at 60 FPS, the same time at any rate (counts at %#" PRIx64 ")\n",
               u1_settle_stop0,u1_settle_crawl0,(uint64_t)c);
    if (u1_damp_w)
        printf("U1 physics: artificial damping %.4f / %.4f per 60 FPS step, the same loss per second at any rate\n",
               u1_damp_v0,u1_damp_w0);
}
/* The job system's counter wait (corelib job scheduling: until [counter+0x20] == or <= a target),
 * from Mevlock's dev fork: a job worker that finds the counter not there yet suspends its job
 * (SuspendJob) and retries when the job runs again, which may be on another worker; other threads
 * sleep 1 ms and retry in place. On the PS4 each worker owns a core and the counter is there in
 * time. With 4 cores the jobs it waits for lag: U2's water Draw waits with a render command
 * context open, resumed on another worker and failed "m_workerThreadIndex ==
 * GetCurrentWorkerThreadIndex()" (End) and "cmdBuf.m_bInUse == false" (Begin, on the worker it
 * left). A worker with a render context open (the Begin/End hooks in runtime_pad.c) now first
 * retries in place (SwitchToThread, then 1 ms sleeps, up to BB_JOB_LOCK_WAIT_MS, default 250;
 * 0: off) and suspends its job only after that, as before; other workers suspend at once. The
 * counter is read again on every try. */
extern _Thread_local int runtime_ndgi_open; /* runtime_fiber.c */
static uint64_t job_lock_try;
static unsigned job_lock_wait_ms=250;
static volatile long job_lock_fallbacks;
static ABI int job_lock_wait(uint64_t counter, uint64_t a, uint32_t b) {
    typedef int (ABI *Try)(uint64_t, uint64_t, uint32_t);
    const Try try_value=(Try)(uintptr_t)job_lock_try;
    const volatile uint64_t *value=(const volatile uint64_t *)(uintptr_t)(counter+0x20);
#define try_lock(x,y) try_value(*value,(x),(y))
    /* Without a render context open the job may move: suspend at once, as the game does (waiting
     * in place for every counter starved the job system: 3.6 fps loading with 4 cores). */
    if (!runtime_ndgi_open) return 0;
#ifdef _WIN32
    for (unsigned i=0;i<16;++i) {
        if (try_lock(a,b)&0xff) return 1;
        SwitchToThread();
    }
    for (unsigned ms=0;ms<job_lock_wait_ms;++ms) {
        if (try_lock(a,b)&0xff) return 1;
        Sleep(1);
    }
#else
    for (unsigned i=0;i<job_lock_wait_ms*10;++i) {
        if (try_lock(a,b)&0xff) return 1;
        usleep(100);
    }
#endif
    if (try_lock(a,b)&0xff) return 1;
    const long n=__atomic_add_fetch(&job_lock_fallbacks,1,__ATOMIC_RELAXED);
    if (n<=20) printf("Job wait: a worker with a render context open waited %u ms in vain, its job suspends (%ld)\n",
                      job_lock_wait_ms,n);
    return 0;
#undef try_lock
}
/* jmp [rip+0]; dq target */
static size_t jump_abs(unsigned char *t, uint64_t target) {
    t[0]=0xff; t[1]=0x25; memset(t+2,0,4); memcpy(t+6,&target,8);
    return 14;
}
/* US 1.02 (CUSA02320, as CUSA02344), all three games: the try is inlined (counter r15, target r14,
 * mode ebx) and the worker check is in al:
 *   mov rcx,[r15+0x20]; cmp ebx,1; jne; cmp rcx,r14; setle cl; jmp; test ebx,ebx; jne; cmp rcx,r14;
 *   sete cl; test cl,cl; jne done; test al,al; je not_a_worker; nop10; (suspend loop:) mov rdi,r15;
 *   mov rsi,r14; mov edx,ebx; call SuspendJob
 * The game keeps an uncalled copy of the try function, which job_lock_wait calls. */
static void patch_job_lock_wait_us(uint64_t image_size) {
    const int64_t at=find_unique_pattern(image_size, "498b4f20 83fb01 75?? 4c39f1 0f9ec1 eb?? 85db 75?? 4c39f1 0f94c1 84c9 75?? 84c0 74?? "
                                                     "662e0f1f840000000000 4c89ff 4c89f6 89da e8????????");
    const int64_t try_at=find_unique_pattern(image_size, "83fa01 7507 4839f7 0f9ec0 c3 85d2 7507 4839f7 0f94c0 c3");
    if (at<0 || try_at<0) { printf("Job wait: pattern not found, not patched\n"); return; }
    unsigned char *p=image+at;
    job_lock_try=(uint64_t)(uintptr_t)(image+try_at);
    const uint64_t done=(uint64_t)(uintptr_t)(p+31+(int8_t)p[30]);
    const uint64_t not_worker=(uint64_t)(uintptr_t)(p+35+(int8_t)p[34]);
    const uint64_t suspend_loop=(uint64_t)(uintptr_t)(p+45);
    unsigned char *t=near_image_memory(4096);
    if (!t) { printf("Job wait: no thunk memory, not patched\n"); return; }
    size_t k=0;
    const uintptr_t host=(uintptr_t)job_lock_wait;
    t[k++]=0x84; t[k++]=0xc0; t[k++]=0x75; t[k++]=0x0e;                 /* test al,al; jnz worker */
    k+=jump_abs(t+k,not_worker);                                         /* not a worker */
    static const unsigned char args[]={0x4c,0x89,0xff,0x4c,0x89,0xf6,0x89,0xda}; /* rdi=r15 (the counter), rsi=r14, edx=ebx */
    memcpy(t+k,args,sizeof(args)); k+=sizeof(args);
    t[k++]=0x48; t[k++]=0xb8; memcpy(t+k,&host,8); k+=8;                /* movabs rax, job_lock_wait */
    t[k++]=0xff; t[k++]=0xd0;                                           /* call rax (rsp aligned as at the original call) */
    t[k++]=0x84; t[k++]=0xc0;                                           /* test al,al */
    t[k++]=0x74; t[k++]=0x0e;                                           /* jz suspend */
    k+=jump_abs(t+k,done);                                               /* there */
    k+=jump_abs(t+k,suspend_loop);                                       /* suspend as before */
    const int32_t to=(int32_t)((int64_t)(uintptr_t)t-(int64_t)(uintptr_t)(p+31+5));
    p[31]=0xe9; memcpy(p+32,&to,4);                                     /* replaces test al,al; je */
    memset(p+36,0x90,9);
    printf("Job wait: workers with a render context open wait for a job counter in place for up to %u ms before suspending their job (0x%" PRIx64 ", US)\n",
           job_lock_wait_ms,(uint64_t)at);
}
static void patch_job_lock_wait(uint64_t image_size) {
    const char *env=getenv("BB_JOB_LOCK_WAIT_MS");
    if (env) job_lock_wait_ms=(unsigned)strtoul(env,NULL,10);
    if (!job_lock_wait_ms) { printf("Job wait: BB_JOB_LOCK_WAIT_MS=0, workers suspend at once\n"); return; }
#ifdef _WIN32
    /* By default only on CPUs with up to 12 hardware threads, where the crash happens (4 and 6
     * cores). With more, a free worker takes the suspended job at once, and waiting in place cost
     * U3's Cartagena square 92 -> 50 FPS on a big CPU. BB_JOB_LOCK_WAIT_MS turns it on anywhere. */
    const DWORD threads=GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (!env && threads>12) {
        printf("Job wait: workers suspend at once (%lu hardware threads; BB_JOB_LOCK_WAIT_MS=250 to wait)\n",
               (unsigned long)threads);
        return;
    }
#endif
    /* mov rdi,[rbx+0x20]; mov rsi,r15; mov edx,r14d; call try; test al,al; jne done;
     * test r12b,r12b; je not_a_worker; nop5; (suspend loop:) mov rdi,rbx; mov rsi,r15; mov edx,r14d; call SuspendJob */
    const int64_t at=find_unique_pattern(image_size, "488b7b20 4c89fe 4489f2 e8???????? 84c0 75?? 4584e4 74?? 0f1f440000 "
                                                     "4889df 4c89fe 4489f2 e8????????");
    if (at<0) { patch_job_lock_wait_us(image_size); return; }
    unsigned char *p=image+at;
    int32_t rel; memcpy(&rel,p+11,4);
    job_lock_try=(uint64_t)(uintptr_t)(p+15+rel);
    const uint64_t done=(uint64_t)(uintptr_t)(p+19+(int8_t)p[18]);
    const uint64_t not_worker=(uint64_t)(uintptr_t)(p+24+(int8_t)p[23]);
    const uint64_t suspend_loop=(uint64_t)(uintptr_t)(p+29);
    unsigned char *t=near_image_memory(4096);
    if (!t) { printf("Job wait: no thunk memory, not patched\n"); return; }
    size_t k=0;
    const uintptr_t host=(uintptr_t)job_lock_wait;
    static const unsigned char test_r12b[]={0x45,0x84,0xe4,0x75,0x0e};   /* test r12b,r12b; jnz worker */
    memcpy(t+k,test_r12b,sizeof(test_r12b)); k+=sizeof(test_r12b);
    k+=jump_abs(t+k,not_worker);                                         /* not a worker */
    static const unsigned char args[]={0x48,0x89,0xdf,0x90,0x4c,0x89,0xfe,0x44,0x89,0xf2}; /* rdi=rbx (the counter), rsi=r15, edx=r14d */
    memcpy(t+k,args,sizeof(args)); k+=sizeof(args);
    t[k++]=0x48; t[k++]=0xb8; memcpy(t+k,&host,8); k+=8;                /* movabs rax, job_lock_wait */
    t[k++]=0xff; t[k++]=0xd0;                                           /* call rax (rsp aligned as at the original calls) */
    t[k++]=0x84; t[k++]=0xc0;                                           /* test al,al */
    t[k++]=0x74; t[k++]=0x0e;                                           /* jz suspend */
    k+=jump_abs(t+k,done);                                               /* acquired */
    k+=jump_abs(t+k,suspend_loop);                                       /* suspend as before */
    const int32_t to=(int32_t)((int64_t)(uintptr_t)t-(int64_t)(uintptr_t)(p+19+5));
    p[19]=0xe9; memcpy(p+20,&to,4);                                     /* replaces test r12b,r12b; je */
    printf("Job wait: workers with a render context open wait for a job counter in place for up to %u ms before suspending their job (0x%" PRIx64 ")\n",
           job_lock_wait_ms,(uint64_t)at);
}
/* Naughty Dog's job manager (all three games): the six NdJobWorkerThreads spin on their queues
 * with `pause` unless the manager's sleep flag (byte +0x59, set by its own SetSleepMode) is on.
 * With it on, an idle worker waits on the manager's condition variable after 1000 spins (10 ms
 * timeout) and every job submission wakes them. On the PS4 each worker owns a core and the flag
 * stays off; on a 4-core CPU (Steam Deck) the spinning workers starve the GPU command thread.
 * The flag is treated as on in the worker loop, in its re-check before waiting and in the submit
 * path: all three or none. Found by BilalReloaded
 * (github.com/bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port, JOB_SLEEP_PATCHES in
 * tools/probe_uncharted.py) on 01.09. The retail 01.02 (the EU dump) has the same three sites:
 * its worker loop is identical, but its re-check loads the manager through r13 (not r15) and its
 * submit path tests rdi and jumps with a short je. A build that matches no set keeps spinning.
 * BB_JOB_SLEEP=0 keeps the spinning workers. */
static void patch_job_sleep(uint64_t image_size) {
    const char *env=getenv("BB_JOB_SLEEP");
    if (env && env[0]=='0') { printf("Job workers: spin while idle (BB_JOB_SLEEP=0)\n"); return; }
#ifdef _WIN32
    /* Sleeping workers free the cores of small CPUs, but cost ~8% in busy scenes on a 16-thread
     * one (U3 Cartagena square: 87 vs 94 FPS). By default up to 12 hardware threads (6-core CPUs
     * such as the i5-10400 doubled their CPU load without it, fork issue #3);
     * BB_JOB_SLEEP=1 forces it. */
    const DWORD threads=GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (!env && threads>12) { printf("Job workers: spin while idle (%lu hardware threads)\n",(unsigned long)threads); return; }
#endif
    struct Patch {
        const char *name, *pattern;
        unsigned offset, original_size, size;
        unsigned char original[2], replacement[6];
    };
    static const struct Patch builds[][3]={
        {
            /* je past the sleep -> nop nop */
            {"worker loop","4d8d7001 807f5900 74?? 4981f8e8030000 7c??",8,1,2,{0x74},{0x90,0x90}},
            {"re-check before waiting","498b07 80785900 74?? 4889c7 4883ef80",7,1,2,{0x74},{0x90,0x90}},
            /* je rel32 past the wake-up -> 6-byte nop */
            {"job submission wakes them","80785900 0f84????0000 4883c060",4,2,6,{0x0f,0x84},
             {0x66,0x0f,0x1f,0x44,0x00,0x00}},
        },
        {
            /* 01.02: same sites, r13 in the re-check and a short je through rdi in the submit */
            {"worker loop","4d8d7001 807f5900 74?? 4981f8e8030000 7c??",8,1,2,{0x74},{0x90,0x90}},
            {"re-check before waiting","498b4500 80785900 74?? 4889c7 4883ef80",8,1,2,{0x74},{0x90,0x90}},
            {"job submission wakes them","807f5900 74?? 4883c760 beffffffff",4,1,2,{0x74},{0x90,0x90}},
        },
    };
    const size_t nbuilds=sizeof(builds)/sizeof(builds[0]);
    for (size_t b=0;b<nbuilds;++b) {
        int64_t at[3];
        size_t i;
        for (i=0;i<3;++i) {
            at[i]=find_unique_pattern(image_size,builds[b][i].pattern);
            if (at[i]<0 || memcmp(image+at[i]+builds[b][i].offset,builds[b][i].original,
                                  builds[b][i].original_size))
                break;
        }
        if (i<3) {
            if (b+1<nbuilds) continue;
            printf("Job workers: %s not found, idle workers keep spinning\n",builds[b][i].name);
            return;
        }
        for (i=0;i<3;++i) {
            memcpy(image+at[i]+builds[b][i].offset,builds[b][i].replacement,builds[b][i].size);
            printf("Job workers: %s at %#" PRIx64 " (idle workers sleep)\n",builds[b][i].name,
                   (uint64_t)at[i]+builds[b][i].offset);
        }
        /* After the re-check an idle worker waits up to 10 ms (mov edx, 10: milliseconds; 10000 in
         * code that takes microseconds) without looking at the queue again. A job resumed by a
         * counter wakes nobody (on the PS4 the workers never sleep), so some of a frame's work
         * waited for that timeout and frames started up to ~10 ms late, by a different amount each:
         * uneven steps and drops on CPUs where the workers sleep. From Mevlock's dev builds
         * (f4c3054d: U1 ch7, 8-thread laptop, step spread 5.1 ms at 10 ms, 1.1 ms at 1 ms). The
         * wait is BB_JOB_SLEEP_MS (default 1; 10: the game's). */
        unsigned char *wait=image+at[1]+builds[b][1].offset+13; /* the cmp is at offset-4, mov edx 17 after it */
        const char *ms_env=getenv("BB_JOB_SLEEP_MS");
        const int ms=ms_env ? atoi(ms_env) : 1;
        int32_t wait_value=0;
        if (wait[0]==0xba) memcpy(&wait_value,wait+1,4);
        if (ms>0 && ms<128 && wait_value==10) { const int32_t v=ms; memcpy(wait+1,&v,4); }
        else if (ms>0 && ms<128 && wait_value==10000) { const int32_t v=ms*1000; memcpy(wait+1,&v,4); }
        if (wait_value==10 || wait_value==10000)
            printf("Job workers: idle wait %d ms (the game's: 10 ms; BB_JOB_SLEEP_MS)\n",ms>0 && ms<128 ? ms : 10);
        else
            printf("Job workers: idle wait not found at %#" PRIx64 ", left at the game's\n",(uint64_t)(wait-image));
        return;
    }
}
/* The engine's job runner copies a descriptor it reaches through the job's record
 * (mov rax, [r10+8]; mov rcx, [rax+0x20]); a job run before its descriptor was set read address 0x20
 * and the game stopped (BilalReloaded's port 0.8.0, its #205 #304 #326, all three games). From
 * Mevlock's dev builds: before the two loads a jump goes to a stub in the function's dead assert path
 * (it keeps its int 0x41 first); a null pointer ends the job at the function's own exit, otherwise the
 * loads run and it jumps back. 1.02 code (US CUSA02320, EU/Russian CUSA02344, EU 1.02): the same bytes
 * in those dumps. Both sites are found by their exact bytes and patched only together, at the distance
 * the jumps were made for (1.00 has its own sites, below). BB_JOB_GUARD=0: off. */
static void patch_job_descriptor_guard(uint64_t image_size) {
    const char *env=getenv("BB_JOB_GUARD");
    if (env && env[0]=='0') return;
    static const struct {
        const char *game, *loads, *cave;
        unsigned char jump[27], stub[24];
        int64_t distance;
    } builds[]={
        {"U1","49c7424800000000488b05a4b6b80049894210498b4208488b4820","488b05efe6a9004885c07427488d3d2ce91e00488d35c4e7",
         {0x49,0xc7,0x42,0x48,0x00,0x00,0x00,0x00,0x48,0x8b,0x05,0xa4,0xb6,0xb8,0x00,0x49,0x89,0x42,0x10,0xe9,0xff,0x0a,0x00,0x00,0x90,0x90,0x90},
         {0xcd,0x41,0x49,0x8b,0x42,0x08,0x48,0x85,0xc0,0x0f,0x84,0x9a,0xff,0xff,0xff,0x48,0x8b,0x48,0x20,0xe9,0xee,0xf4,0xff,0xff},0xb15},
        {"U2","49c7424800000000488b0514e4940049894210498b4208488b4820","488b05618484004885c07427488d3dfa731800488d35ef71",
         {0x49,0xc7,0x42,0x48,0x00,0x00,0x00,0x00,0x48,0x8b,0x05,0x14,0xe4,0x94,0x00,0x49,0x89,0x42,0x10,0xe9,0xfd,0x0a,0x00,0x00,0x90,0x90,0x90},
         {0xcd,0x41,0x49,0x8b,0x42,0x08,0x48,0x85,0xc0,0x0f,0x84,0x9a,0xff,0xff,0xff,0x48,0x8b,0x48,0x20,0xe9,0xf0,0xf4,0xff,0xff},0xb13},
        {"U3","49c7424800000000488b05c4c3d60049894210498b4208488b4820","488b05418dc6004885c07427488d3d08414f00488d35fd3e",
         {0x49,0xc7,0x42,0x48,0x00,0x00,0x00,0x00,0x48,0x8b,0x05,0xc4,0xc3,0xd6,0x00,0x49,0x89,0x42,0x10,0xe9,0xfd,0x0a,0x00,0x00,0x90,0x90,0x90},
         {0xcd,0x41,0x49,0x8b,0x42,0x08,0x48,0x85,0xc0,0x0f,0x84,0x9a,0xff,0xff,0xff,0x48,0x8b,0x48,0x20,0xe9,0xf0,0xf4,0xff,0xff},0xb13},
    };
    for (size_t b=0;b<sizeof(builds)/sizeof(*builds);++b) {
        const int64_t loads=find_unique_pattern(image_size,builds[b].loads);
        if (loads<0) continue;
        const int64_t cave=find_unique_pattern(image_size,builds[b].cave);
        if (cave-loads!=builds[b].distance) {
            printf("Job descriptor guard: %s 1.02 loads found, its stub site not where expected; not patched\n",builds[b].game);
            return;
        }
        memcpy(image+cave,builds[b].stub,sizeof(builds[b].stub));
        memcpy(image+loads,builds[b].jump,sizeof(builds[b].jump));
        printf("Job descriptor guard: %s 1.02 job runner skips a job without its descriptor (%#" PRIx64 ", stub %#" PRIx64 ")\n",
               builds[b].game,(uint64_t)loads,(uint64_t)cave);
        return;
    }
    /* 1.00 code (EU CUSA02343 and US CUSA02320 1.00, Mevlock 726f47db): the job function is not inlined
     * there; the same two loads follow its descriptor copy (mov rax, [rbx+8]; mov rcx, [rax+0x20]) and
     * jump to a stub in the dead assert path of a nearby job type check (int 0x41 kept first); a null
     * pointer goes to the function's profiler scope pop and exit. */
    static const struct {
        const char *game, *loads, *cave;
        unsigned char jump[21], stub[24];
        int64_t distance;
    } builds_100[]={
        {"U1","48895348e870dcf0ff48894310488b4308488b4820","e85866e7ff4885c07427488d3dd8d03200488d35fad03200",
         {0x48,0x89,0x53,0x48,0xe8,0x70,0xdc,0xf0,0xff,0x48,0x89,0x43,0x10,0xe9,0x8c,0x05,0x00,0x00,0x90,0x90,0x90},
         {0xcd,0x41,0x48,0x8b,0x43,0x08,0x48,0x85,0xc0,0x0f,0x84,0xc8,0xfb,0xff,0xff,0x48,0x8b,0x48,0x20,0xe9,0x61,0xfa,0xff,0xff},0x59c},
        {"U2","48895348e8109ef0ff48894310488b4308488b4820","e858d6e6ff4885c07427488d3df8fd5600488d351afe5600",
         {0x48,0x89,0x53,0x48,0xe8,0x10,0x9e,0xf0,0xff,0x48,0x89,0x43,0x10,0xe9,0x9c,0x05,0x00,0x00,0x90,0x90,0x90},
         {0xcd,0x41,0x48,0x8b,0x43,0x08,0x48,0x85,0xc0,0x0f,0x84,0xb8,0xfb,0xff,0xff,0x48,0x8b,0x48,0x20,0xe9,0x51,0xfa,0xff,0xff},0x5ac},
        {"U3","48895348e8306cf0ff48894310488b4308488b4820","e8c824e7ff4885c07427488d3dd8df9c00488d35fadf9c00",
         {0x48,0x89,0x53,0x48,0xe8,0x30,0x6c,0xf0,0xff,0x48,0x89,0x43,0x10,0xe9,0x8c,0x05,0x00,0x00,0x90,0x90,0x90},
         {0xcd,0x41,0x48,0x8b,0x43,0x08,0x48,0x85,0xc0,0x0f,0x84,0xc8,0xfb,0xff,0xff,0x48,0x8b,0x48,0x20,0xe9,0x61,0xfa,0xff,0xff},0x59c},
    };
    for (size_t b=0;b<sizeof(builds_100)/sizeof(*builds_100);++b) {
        const int64_t loads=find_unique_pattern(image_size,builds_100[b].loads);
        if (loads<0) continue;
        const int64_t cave=find_unique_pattern(image_size,builds_100[b].cave);
        if (cave-loads!=builds_100[b].distance) {
            printf("Job descriptor guard: %s 1.00 loads found, its stub site not where expected; not patched\n",builds_100[b].game);
            return;
        }
        memcpy(image+cave,builds_100[b].stub,sizeof(builds_100[b].stub));
        memcpy(image+loads,builds_100[b].jump,sizeof(builds_100[b].jump));
        printf("Job descriptor guard: %s 1.00 job runner skips a job without its descriptor (%#" PRIx64 ", stub %#" PRIx64 ")\n",
               builds_100[b].game,(uint64_t)loads,(uint64_t)cave);
        return;
    }
}
/* Job counters are freed only when nothing can still lower them (the cutscene / movie-start freeze; Mevlock's port,
 * 92636b8e and its follow-ups up to 27e2e401, hand ported).
 * The game frees a counter right after the wait it cares about, but not every job that lowers a counter is waited
 * for: U3's particle setup (0xf6dc50, the gparams+0x11 == 0 path) kicks a dependency link onto block+0x98 that
 * nothing waits on, and the frame frees its 27 counters (0xeba720) as soon as MainDraw's wait is over. On the PS4
 * that link has long run by then. Here a job worker can lose its core between taking a job and lowering its counter
 * (the job system unlocks in between); the link then lowers a freed slot, the counter pool hands the lowest free slot
 * to the next new counter, and that counter gets one decrement too many: a job list that starts at == 0 sees -1 and
 * stays parked for good, the frame never ends (players' movie-start freezes).
 * So FreeCounter and the free of WaitForCounterAndFree (their call sites) defer the free while anything names the
 * counter, all checked under the manager lock +0xd50:
 * - a job the manager holds: the wait list, the woken lists, the workers' handoff slots, the queued and the parked job
 *   lists (completion +0x10, wait counters +0x18 / +0x20, a list's start counter +0x20);
 * - a job a worker has TAKEN: at every take the taken job's completion counter is published in the worker's 'held'
 *   slot before the game drops the manager lock after the take (cf_take_hook), and cleared in the release right after
 *   that job's completion (its lock xadd and release, under the same lock) or at the worker's next idle pass;
 * - a GPU counter signal still pending on it (cf_gpu_table).
 * A counter nothing names is freed at once; one that something names waits on a list and is freed as soon as nothing
 * does. The free itself is the game's FreeCounter, run after the manager lock is dropped (or the pool's own steps
 * inside RunJobs, which holds the pool lock). Same code in the three games, EU and US, 1.00 and 1.02. About every
 * 10 s one line: frees, frees that waited, most waiting at once, pool use. BB_COUNTER_FREE=0: off. */
static int cf_on, cf_want;   /* the deferred counter free: on, wanted (BB_COUNTER_FREE) */
static int job_idle_hooked;
static uint64_t job_release_fn, job_manager_global;
static int job_layout_ok;
static int64_t job_release_sites[2]={-1,-1}; /* the release's 2 call sites, before they are re-pointed */
enum { CFL_WORKERS=64 };
typedef struct { uint64_t counter; } CfEntry;
static uint64_t cf_free_fn, cf_wait_fn, cf_completion_ret, cf_alloc_fn;
static long cf_alloc_waits, cf_runjobs_waits;
static uint64_t cf_pool_alloc_fn;   /* the counter pool's slot allocator (called with manager+0xae0) */
/* Frees nothing names any more, waiting for the game's FreeCounter (taken under the manager lock, freed after it is
 * dropped: the manager lock +0xd50 is never held around the pool lock +0xc10) */
static uint64_t *cf_ready; static size_t cf_ready_n, cf_ready_cap;
static uintptr_t cf_lock_fn, cf_unlock_fn;
static uint64_t cf_tls_var;   /* the game's global holding the TLS offset of the current worker's index */
/* The GPU's counter signals (corelib GpuJobSystemCounterSync): slots {counter +0, op dword +8} 16 bytes apart, labels at
 * [+0x200], pending bits at +0x208. The GfxEop handler lowers or sets a slot's counter (lock xadd / xchg), calls
 * CounterChanged, and only then clears the slot and its pending bit, so a pending slot names its counter from the
 * signal's registration until after its decrement and release. 0: not found (then nothing GPU-side is checked). */
static uint64_t cf_gpu_table;
/* Per worker (the game's own worker index), the completion counter of the job it has taken and not yet completed. */
/* One cache line each: idle workers clear theirs while others take and free (no line shared between them). */
static struct { volatile uint64_t c; char pad[56]; } cf_held_slot[CFL_WORKERS];
static int64_t cf_done_off;   /* the taken job's completion in the worker loop's frame: 1.02 [rbp+off], 1.00 [rsp+off] */
/* The game's own worker index of this thread (corelib GetCurrentWorkerThreadIndex: the TLS word v, v^0x8000 when bit
 * 15 is set, else no worker): -1 when it is none. */
static int64_t cf_worker_index(void) {
    uint64_t tcb;
#ifdef _WIN32
    { const uint64_t slot=runtime_thread_tcb_offset(); __asm__ volatile("mov %%gs:(%1),%0" : "=r"(tcb) : "r"(slot)); }
#else
    __asm__ volatile("mov %%fs:0,%0" : "=r"(tcb));
#endif
    if (!tcb || !cf_tls_var) return -1;
    const uint64_t v=*(const volatile uint64_t *)(uintptr_t)(tcb+*(const int64_t *)(uintptr_t)cf_tls_var);
    return (v&0x8000) ? (int64_t)(v^0x8000) : -1;
}
/* Cached once the thread is a worker; -1 is not cached (a worker's first call may come before the game set its
 * index: it would never publish its taken jobs). */
static _Thread_local int cf_widx=-1;
static inline int cf_my_index(void) {
    if (cf_widx<0) { const int64_t i=cf_worker_index(); if (i>=0 && i<CFL_WORKERS) cf_widx=(int)i; }
    return cf_widx;
}
/* Under the manager lock: counters some job or signal still names, waiting to be freed */
static CfEntry *cf_named; static size_t cf_named_n, cf_named_cap;
static size_t cf_named_peak;
static long cf_deferred, cf_freed, cf_named_seen;
static uint64_t cf_last_drain;
/* The worker holds no taken job any more: after its job's completion and release (under the manager lock), or at its
 * idle pass (it took nothing). */
static void cf_pass(void) {
    const int i=cf_my_index();
    if (i>=0 && __atomic_load_n(&cf_held_slot[i].c,__ATOMIC_RELAXED)) __atomic_store_n(&cf_held_slot[i].c,0,__ATOMIC_RELEASE);
}
static inline int cf_list_refs(uint64_t l, uint64_t c) {
    const volatile uint64_t *w=(const volatile uint64_t *)(uintptr_t)l;
    if (w[4]==c) return 1;
    const uint32_t head=*(const volatile uint32_t *)(uintptr_t)l, left=*(const volatile uint32_t *)(uintptr_t)(l+8);
    const uint32_t cap=*(const volatile uint32_t *)(uintptr_t)(l+0x18);
    const uint64_t decls=w[2];
    if (!decls || !cap || cap>0x10000 || left>cap) return 0;
    for (uint32_t k=0;k<left;++k) {
        const volatile uint64_t *d=(const volatile uint64_t *)(uintptr_t)(decls+(uint64_t)((head+k)%cap)*0x40);
        if (d[2]==c || d[3]==c || d[4]==c) return 1;
    }
    return 0;
}
/* Under the manager lock: does anything still name the counter? */
static int cf_referenced(uint64_t m, uint64_t c) {
    uint64_t workers=*(const volatile uint64_t *)(uintptr_t)(m+0x100);
    if (workers>CFL_WORKERS) workers=CFL_WORKERS;
    for (uint64_t w=0;w<workers;++w) if (__atomic_load_n(&cf_held_slot[w].c,__ATOMIC_ACQUIRE)==c) return 1;   /* a taken job */
    uint64_t n=*(const volatile uint64_t *)(uintptr_t)(m+0x4ee0);
    const uint64_t waits=*(const volatile uint64_t *)(uintptr_t)(m+0x4ed8);
    if (n>0x100) n=0x100;
    for (uint64_t i=0;i<n && waits;++i) {
        const volatile uint64_t *e=(const volatile uint64_t *)(uintptr_t)(waits+i*0x80);
        if (e[2]==c || e[3]==c || e[4]==c) return 1;
    }
    const uint64_t q=*(const volatile uint64_t *)(uintptr_t)(m+0x4f10);
    for (int p=0;p<8 && q;++p) {
        const uint64_t base=q+(uint64_t)p*0x2078;
        uint64_t woken=*(const volatile uint64_t *)(uintptr_t)(base+0x2038);
        const uint64_t entries=*(const volatile uint64_t *)(uintptr_t)(base+0x2070);
        if (woken>0x100) woken=0x100;
        for (uint64_t i=0;i<woken && entries;++i) {
            const volatile uint64_t *e=(const volatile uint64_t *)(uintptr_t)(entries+i*0x80);
            if (e[2]==c || e[3]==c || e[4]==c) return 1;
        }
        uint64_t lists=*(const volatile uint64_t *)(uintptr_t)base;
        if (lists>0x400) lists=0x400;
        for (uint64_t i=0;i<lists;++i) {
            const uint64_t l=*(const volatile uint64_t *)(uintptr_t)(base+0x38+i*8);
            if (l && cf_list_refs(l,c)) return 1;
        }
    }
    for (uint64_t w=0;w<workers;++w) {
        const volatile uint64_t *e=(const volatile uint64_t *)(uintptr_t)(m+0x780+w*0x80);
        if (e[2]==c || e[3]==c || e[4]==c) return 1;
    }
    if (cf_gpu_table) {   /* a GPU signal still pending on it */
        const uint64_t pend=*(const volatile uint64_t *)(uintptr_t)(cf_gpu_table+0x208);
        for (uint64_t b=pend;b;b&=b-1) {
            const int k=__builtin_ctzll(b);
            if (*(const volatile uint64_t *)(uintptr_t)(cf_gpu_table+(uint64_t)k*16)==c) return 1;
        }
    }
    uint64_t node=*(const volatile uint64_t *)(uintptr_t)(m+0x4ed0);
    for (int k=0;k<1024 && node;++k) {
        const volatile uint64_t *nd=(const volatile uint64_t *)(uintptr_t)node;
        if (nd[0] && cf_list_refs(nd[0],c)) return 1;
        node=nd[1];
    }
    return 0;
}
static void cf_ready_push(uint64_t c) {
    if (cf_ready_n==cf_ready_cap) {
        const size_t cap=cf_ready_cap ? cf_ready_cap*2 : 1024;
        uint64_t *r=realloc(cf_ready,cap*sizeof(*r));
        if (!r) { fprintf(stderr,"STOP: job counter free: out of memory\n"); runtime_quit(21); }
        cf_ready=r; cf_ready_cap=cap;
    }
    cf_ready[cf_ready_n++]=c;
}
static void cf_name(uint64_t c) {
    if (cf_named_n==cf_named_cap) {
        const size_t cap=cf_named_cap ? cf_named_cap*2 : 64;
        CfEntry *r=realloc(cf_named,cap*sizeof(*r));
        if (!r) { fprintf(stderr,"STOP: job counter free: out of memory\n"); runtime_quit(21); }
        cf_named=r; cf_named_cap=cap;
    }
    cf_named[cf_named_n++].counter=c;
    if (cf_named_n>cf_named_peak) cf_named_peak=cf_named_n;
}
/* About every 10 s one line: the numbers are taken under the manager lock (cf_stats_take) and printed after it is
 * dropped (cf_stats_print): a printf that blocks (a full output pipe) must not hold up every worker that wants it. */
typedef struct { int due; long deferred, freed, seen; size_t named, peak; int held; uint64_t used; uint32_t size; } CfStats;
static void cf_stats_take(uint64_t m, CfStats *out) {
    const uint64_t now=__builtin_ia32_rdtsc();
    static uint64_t printed;
    out->due=0;
    if (!printed) printed=now;
    if (now-printed<=UINT64_C(40000000000)) return;   /* about every 10 s */
    printed=now;
    /* the pool (manager+0xae0): bitmap +0x20 (32 words), size +0x128 */
    const uint64_t pool=m+0xae0;
    uint64_t used=0;
    for (int k=0;k<32;++k) used+=(uint64_t)__builtin_popcountll(*(const volatile uint64_t *)(uintptr_t)(pool+0x20+k*8));
    int held=0; for (int k=0;k<CFL_WORKERS;++k) held+=cf_held_slot[k].c!=0;
    *out=(CfStats){1,cf_deferred,__atomic_load_n(&cf_freed,__ATOMIC_RELAXED),cf_named_seen,cf_named_n,cf_named_peak,held,used,
                   *(const volatile uint32_t *)(uintptr_t)(pool+0x128)};
}
static void cf_stats_print(const CfStats *st) {
    if (!st->due) return;
    printf("Job counters: %ld frees, %ld done, %ld waited (a job or signal still named the counter), waiting now %zu, most "
           "waiting at once %zu, taken jobs holding a counter now %d; pool %llu of %u in use\n",st->deferred,st->freed,st->seen,
           st->named,st->peak,st->held,(unsigned long long)st->used,st->size);
    fflush(stdout);
}

/* Under the manager lock: the waiting counters nothing names any more go to the ready list. */
static void cf_drain(uint64_t m) {
    for (size_t i=0;i<cf_named_n;) {
        if (cf_referenced(m,cf_named[i].counter)) { ++i; continue; }
        cf_ready_push(cf_named[i].counter);
        cf_named[i]=cf_named[--cf_named_n];
    }
    cf_last_drain=__builtin_ia32_rdtsc();
}
/* The ready frees are taken under the manager lock and freed after it is dropped: by the game's FreeCounter (it takes
 * the pool lock +0xc10 itself), or, from inside RunJobs (which holds +0xc10 already), by the pool's own steps: the slot
 * spin lock (pool+0), the name/line/user/TSC words cleared, the slot's bit cleared, the spin lock dropped. The caller
 * holds no manager lock. */
/* Under the manager lock: up to 256 ready frees taken off the list. */
static size_t cf_take_ready(uint64_t *batch) {
    size_t n=0;
    while (cf_ready_n && n<256) batch[n++]=cf_ready[--cf_ready_n];
    return n;
}
/* Frees taken off the ready list, freed with no manager lock held: by the game's FreeCounter (it takes the pool lock
 * +0xc10 itself), or, from inside RunJobs (which holds +0xc10 already), by the pool's own steps: the slot spin lock
 * (pool+0), the name/line/user/TSC words cleared, the slot's bit cleared, the spin lock dropped. */
static void cf_free_batch(uint64_t m, const uint64_t *batch, size_t n, int pool_locked) {
    typedef void (ABI *Free)(uint64_t);
    for (size_t k=0;k<n;++k) {
        if (!pool_locked) { ((Free)(uintptr_t)cf_free_fn)(batch[k]); continue; }
        const uint64_t pool=m+0xae0, c=batch[k];
        volatile uint64_t *spin=(volatile uint64_t *)(uintptr_t)pool;
        for (;;) { uint64_t z=0; if (__atomic_compare_exchange_n(spin,&z,~UINT64_C(0),0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) break; __builtin_ia32_pause(); }
        const uint64_t idx=(c-*(const volatile uint64_t *)(uintptr_t)(pool+0x120))>>7;
        volatile uint64_t *w=(volatile uint64_t *)(uintptr_t)c;
        w[3]=0; w[2]=0; w[1]=0; w[0]=0;
        *(volatile uint64_t *)(uintptr_t)(pool+0x20+(idx>>6)*8)&=~(UINT64_C(1)<<(idx&63));
        __atomic_store_n(spin,0,__ATOMIC_RELEASE);
    }
    if (n) __atomic_add_fetch(&cf_freed,(long)n,__ATOMIC_RELAXED);
}
/* The ready frees, taken under the manager lock and freed after it is dropped. The caller holds no manager lock. */
static void cf_flush(uint64_t m, int pool_locked) {
    typedef int32_t (ABI *MutexOp)(uint64_t);
    uint64_t batch[256];
    for (;;) {
        ((MutexOp)cf_lock_fn)(m+0xd50);
        const size_t n=cf_take_ready(batch);
        const int more=cf_ready_n!=0;
        ((MutexOp)cf_unlock_fn)(m+0xd50);
        cf_free_batch(m,batch,n,pool_locked);
        if (!more) return;
    }
}
/* One manager lock per free (the game's own FreeCounter takes none): the check, and the ready frees taken off the list
 * under the same lock. With 3 locks per free U3's market lost about 10% (160 vs 179 FPS); with one, the deferral
 * on 178 / 183 FPS, off 180 / 184 (2026-12-17). */
static __attribute__((noinline)) void cf_free_deferred(uint64_t c) {
    typedef int32_t (ABI *MutexOp)(uint64_t);
    typedef void (ABI *Free)(uint64_t);
    const uint64_t m=*(const volatile uint64_t *)(uintptr_t)job_manager_global;
    if (!c || !m) { ((Free)(uintptr_t)cf_free_fn)(c); return; }
    uint64_t batch[256];
    ((MutexOp)cf_lock_fn)(m+0xd50);
    ++cf_deferred;
    if (cf_referenced(m,c)) { cf_name(c); ++cf_named_seen; }   /* something still names it: it waits */
    else cf_ready_push(c);
    if (cf_named_n && __builtin_ia32_rdtsc()-cf_last_drain>100000) cf_drain(m);   /* at most about every 25 us */
    CfStats st;
    cf_stats_take(m,&st);
    const size_t n=cf_take_ready(batch);
    const int more=cf_ready_n!=0;
    ((MutexOp)cf_unlock_fn)(m+0xd50);
    cf_stats_print(&st);
    cf_free_batch(m,batch,n,0);
    if (more) cf_flush(m,0);
}
static ABI void cf_free_hook(uint64_t c) { cf_free_deferred(c); }
/* The take: the worker has taken a job under the manager lock and is about to drop it (this hook is the call of the
 * unlock right after the take). The job's completion counter is already in the worker loop's frame (the slot the
 * completion reads later); it is published before the unlock, so a free (which checks under the same lock) sees the
 * job either still in the manager's lists or here. frame: 1.02 rbp, 1.00 the caller's rsp. */
static ABI int32_t cf_take_hook(uint64_t mutex, uint64_t frame) {
    typedef int32_t (ABI *MutexOp)(uint64_t);
    const int i=cf_my_index();
    if (i>=0) __atomic_store_n(&cf_held_slot[i].c,*(const volatile uint64_t *)(uintptr_t)(frame+(uint64_t)cf_done_off),__ATOMIC_RELEASE);
    return ((MutexOp)cf_unlock_fn)(mutex);
}
/* Under the manager lock, after a drain: will a slot come back without this thread? A free on the ready list will; a
 * waiting one comes back once what names it is done, unless that is this worker's own taken job (its completion
 * comes only after this allocation returns: waiting for it never ends). */
static int cf_frees_on_their_way(void) {
    if (cf_ready_n) return 1;
    const int me=cf_my_index();
    const uint64_t mine=me>=0 ? __atomic_load_n(&cf_held_slot[me].c,__ATOMIC_ACQUIRE) : 0;
    for (size_t i=0;i<cf_named_n;++i) if (!mine || cf_named[i].counter!=mine) return 1;
    return 0;
}
/* The pool full while frees wait: drain and try again until a slot comes, or until no free can come back without
 * this thread (then the game's own result: the pool is full, as it would be without the deferral). What a free waits
 * for is a taken job's completion, a queued job or a GPU signal; a wait of more than 2 s is logged (with what the
 * frees wait for), so a stall shows. `pool_locked`: the caller holds the pool lock (RunJobs). */
typedef uint64_t (*CfRetry)(const uint64_t *args);
static uint64_t cf_wait_for_slot(uint64_t r, CfRetry retry, const uint64_t *args, int pool_locked, long *waits, const char *who) {
    typedef int32_t (ABI *MutexOp)(uint64_t);
    const uint64_t m=*(const volatile uint64_t *)(uintptr_t)job_manager_global;
    uint64_t since=0; int told=0;
    for (int first=1;m && !r;first=0) {
        ((MutexOp)cf_lock_fn)(m+0xd50);
        cf_drain(m);
        const int coming=cf_frees_on_their_way();
        const size_t named=cf_named_n, ready=cf_ready_n;
        ((MutexOp)cf_unlock_fn)(m+0xd50);
        cf_flush(m,pool_locked);
        r=retry(args);
        if (r) break;
        if (!coming) {
            if (named) { static long own; const long n=__atomic_add_fetch(&own,1,__ATOMIC_RELAXED);
                         if (n<=20) { printf("Job counters: %s found the pool full; the %zu frees that wait are for this worker's own "
                                             "job: the game's own result (no counter)\n",who,named); fflush(stdout); } }
            break;
        }
        const uint64_t now=__builtin_ia32_rdtsc();
        if (first) {
            since=now;
            const long n=__atomic_add_fetch(waits,1,__ATOMIC_RELAXED);
            if (n<=20) { printf("Job counters: %s found the pool full while frees wait: waiting for them (%ld)\n",who,n); fflush(stdout); }
        } else if (!told && now-since>UINT64_C(8000000000)) {   /* about 2 s */
            told=1;
            printf("WARNING: Job counters: %s has waited about 2 s for a counter (%zu frees wait for a job or GPU signal, %zu ready)\n",
                   who,named,ready);
            fflush(stdout);
        }
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
    return r;
}
/* AllocateCounter (its call sites): the game's own, and on a full pool while frees wait the wait above. */
static uint64_t cf_alloc_retry(const uint64_t *a) {
    typedef uint64_t (ABI *Alloc)(uint64_t, uint64_t, uint64_t, uint64_t);
    return ((Alloc)(uintptr_t)cf_alloc_fn)(a[0],a[1],a[2],a[3]);
}
static ABI uint64_t cf_alloc_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    const uint64_t args[4]={a,b,c,d};
    return cf_wait_for_slot(cf_alloc_retry(args),cf_alloc_retry,args,0,&cf_alloc_waits,"AllocateCounter");
}
/* RunJobs' own counter allocation (it inlines AllocateCounter: +0xc10 locked, the pool's slot allocator called): the
 * same wait, with the frees done by the pool's own steps (this thread holds +0xc10; it takes the manager lock only
 * around the drain, and nothing takes +0xc10 inside the manager lock). Otherwise the game's own result (RunJobs then
 * gives its jobs no completion counter, as without the deferral). */
static uint64_t cf_pool_retry(const uint64_t *a) {
    typedef uint64_t (ABI *Alloc)(uint64_t);
    return ((Alloc)(uintptr_t)cf_pool_alloc_fn)(a[0]);
}
static ABI uint64_t cf_runjobs_pool_hook(uint64_t pool) {
    const uint64_t args[1]={pool};
    return cf_wait_for_slot(cf_pool_retry(args),cf_pool_retry,args,1,&cf_runjobs_waits,"RunJobs");
}
/* WaitForCounterAndFree: the game's wait, then the deferred free (the game's own body frees at once). The wait may
 * suspend this job and resume it on another worker: nothing thread-local is kept across it. */
static ABI void cf_wait_free_hook(uint64_t c, uint64_t a, uint64_t b) {
    typedef void (ABI *Wait)(uint64_t, uint64_t, uint64_t);
    ((Wait)(uintptr_t)cf_wait_fn)(c,a,b);
    cf_free_deferred(c);
}
static void cf_idle_flush(void) {
    if (!__atomic_load_n(&cf_ready_n,__ATOMIC_RELAXED)) return;
    const uint64_t m=*(const volatile uint64_t *)(uintptr_t)job_manager_global;
    if (m) cf_flush(m,0);
}
/* The release (the job manager's resume step after a counter change) through here: after a job's completion (the
 * worker's lock xadd) this worker holds no job any more; the waiting frees are looked at again. */
static ABI uint64_t job_release_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    typedef uint64_t (ABI *Release)(uint64_t, uint64_t, uint64_t, uint64_t);
    const uint64_t r=((Release)(uintptr_t)job_release_fn)(a,b,c,d);
    if (cf_on) {
        if ((uint64_t)(uintptr_t)__builtin_return_address(0)==cf_completion_ret) cf_pass();
        if (cf_named_n && __builtin_ia32_rdtsc()-cf_last_drain>100000)
            cf_drain(*(const volatile uint64_t *)(uintptr_t)job_manager_global);
    }
    return r;
}
/* The workers' idle check (both idle paths meet there: mov r8, r14; cmp r13d, 3; ja; ...; rdtsc): the worker holds no
 * job or lock there. */
static void __attribute__((ms_abi)) job_idle_pass(uint64_t rdi, uint64_t rsi, uint64_t base, uint64_t r14,
                                                  const RuntimeGuestRegs *regs) {
    (void)rdi; (void)rsi; (void)base; (void)r14; (void)regs;
    if (cf_on) { cf_pass(); cf_idle_flush(); }
}
static void install_job_idle_hook(uint64_t image_size) {
    const char *cf=getenv("BB_COUNTER_FREE");
    cf_want=!(cf && cf[0]=='0');
    if (!cf_want) return;
    /* US / EU-Russian 1.02: mov r8,r14; cmp r13d,3; ja; mov rax,[r15]; mov rcx,[rax+r12*8+d32]; rdtsc.
     * EU 1.02 (CUSA02343): the same with other registers: cmp r12d,3; mov rax,[r13]. */
    static const struct { unsigned char head[7]; unsigned char tail[8]; size_t tail_len; } forms[]={
        {{0x4d,0x89,0xf0,0x41,0x83,0xfd,0x03},{0x49,0x8b,0x07,0x4a,0x8b,0x8c,0xe0},7},
        {{0x4d,0x89,0xf0,0x41,0x83,0xfc,0x03},{0x49,0x8b,0x45,0x00,0x4a,0x8b,0x8c,0xe0},8},
    };
    int64_t site=-1; int found=0;
    for (uint64_t at=0;at+32<=image_size;++at) {
        const unsigned char *c=image+at;
        if (c[0]!=0x4d) continue;
        int form=-1;
        for (int f=0;f<2 && form<0;++f) if (!memcmp(c,forms[f].head,7)) form=f;
        if (form<0) continue;
        size_t j=7;
        if (c[j]==0x0f && c[j+1]==0x87) j+=6;       /* ja rel32 */
        else if (c[j]==0x77) j+=2;                  /* ja rel8 */
        else continue;
        const size_t tl=forms[form].tail_len;
        if (memcmp(c+j,forms[form].tail,tl) || c[j+tl+4]!=0x0f || c[j+tl+5]!=0x31) continue;
        site=(int64_t)at; ++found;
    }
    if (found!=1) { printf("Job workers: idle check %s\n",found ? "not unique" : "not found"); return; }
    if (!callback_thunk(image+site,7,(const void *)job_idle_pass)) { printf("Job workers: idle check not hooked (no thunk memory)\n"); return; }
    job_idle_hooked=1;
}
/* The release's call sites go through job_release_hook (the deferred counter free's job-free point and its frees). */
static void install_job_release_hook(uint64_t image_size) {
    if (!cf_want) return;
    /* the release: push rbp..rbx; sub rsp,0x38; mov [rbp-0x50],rsi; mov [rbp-0x40],rdi; mov rax,[stack guard];
     * (U3: lea rax,[stack guard]); mov rax,[rax]; mov [rbp-0x30],rax; then within 0x30 bytes lea reg,[manager]; and
     * cmp qword [rbx+0x4ee0],0. Found in U1 1.02 0x45c950 / 1.00 0x366690, U2 0xb3bbf0 / 0x4ebbc0, U3 0xda5c20 / 0x49e1e0. */
    static const char head[]="554889e54157415641554154534883ec38488975b048897dc048??05???????? 488b00 488945d0";
    int64_t fn=-1;
    for (uint64_t from=0;from<image_size;) {
        /* find_masked returns -2 on several: scan by hand through the matches */
        int64_t at=-1;
        unsigned char bytes[64], mask[64]; int n=0;
        for (const char *q=head;*q && n<64;) {
            if (*q==' ') { ++q; continue; }
            if (q[0]=='?') { bytes[n]=0; mask[n++]=0; q+=2; continue; }
            unsigned v; sscanf(q,"%2x",&v); bytes[n]=(unsigned char)v; mask[n++]=1; q+=2;
        }
        for (uint64_t i=from;i+n+0x60<=image_size;++i) {
            if (image[i]!=bytes[0]) continue;
            int k=1; while (k<n && (!mask[k] || image[i+k]==bytes[k])) ++k;
            if (k==n) { at=(int64_t)i; break; }
        }
        if (at<0) break;
        from=(uint64_t)at+1;
        int ok=0;
        for (int o=n;o<n+0x30;++o) if (!memcmp(image+at+o,"\x48\x83\xbb\xe0\x4e\x00\x00\x00",8)) ok=1;
        if (!ok) continue;
        if (fn>=0) { printf("Job manager: release not hooked (release not unique)\n"); return; }
        fn=at;
    }
    if (fn<0) { printf("Job manager: release not hooked (release not found)\n"); return; }
    for (int o=0x1c;o<0x40 && !job_manager_global;++o) {
        const unsigned char *c=image+fn+o;
        if ((c[0]==0x4c || c[0]==0x48) && c[1]==0x8d && (c[2]&0xc7)==0x05) {
            int32_t d; memcpy(&d,c+3,4);
            job_manager_global=(uint64_t)(uintptr_t)(c+7+d);
        }
    }
    if (!job_manager_global) { printf("Job manager: release not hooked (manager not found)\n"); return; }
    /* The layout the deferred counter free reads: the release's 0x560 bytes name each of these offsets exactly as
     * often as in all twelve executables (U1-U3, 1.00 and 1.02, EU and US): +0x4ed0 (the parked-list chain) 2,
     * +0x4ed8 (the wait list) 2, +0x4ee0 (its count) 5, +0x4f10 (the queues) 1, +0x4eb0 and +0x4eb8 (the chain's node
     * pool) 2 each, +0x2038 (a priority's woken count) 2, +0x2070 (its woken entries) 1, +0x2040 (its per-worker
     * woken counts) 1, +0x100 (the worker count) 3. */
    static const struct { uint32_t disp; int count; } fp[]={
        {0x4ed0,2},{0x4ed8,2},{0x4ee0,5},{0x4f10,1},{0x4eb0,2},{0x4eb8,2},{0x2038,2},{0x2070,1},{0x2040,1},{0x100,3}};
    job_layout_ok=(uint64_t)fn+0x560<=image_size;
    for (size_t k=0;k<sizeof(fp)/sizeof(*fp) && job_layout_ok;++k) {
        int n=0;
        for (uint64_t i=(uint64_t)fn;i+4<=(uint64_t)fn+0x560;++i) if (!memcmp(image+i,&fp[k].disp,4)) ++n;
        if (n!=fp[k].count) {
            job_layout_ok=0;
            printf("Job manager: the release names +%#x %d times (%d expected): layout not confirmed\n",fp[k].disp,n,fp[k].count);
        }
    }
    job_release_fn=(uint64_t)(uintptr_t)(image+fn);
    unsigned char *t=near_image_memory(64*16);
    if (!t) { printf("Job manager: release not hooked (no thunk memory)\n"); return; }
    const uintptr_t host=(uintptr_t)job_release_hook;
    t[0]=0x48; t[1]=0xb8; memcpy(t+2,&host,8); t[10]=0xff; t[11]=0xe0;   /* movabs rax, job_release_hook; jmp rax */
    /* The release has exactly 2 call sites in all six executables; anything else (a chance e8 + rel32 in data) and
     * nothing is patched. */
    uint64_t at[2]; int sites=0;
    for (uint64_t i=0;i+5<=image_size;++i) {
        if (image[i]!=0xe8) continue;
        int32_t d; memcpy(&d,image+i+1,4);
        if ((int64_t)i+5+d!=fn) continue;
        if (sites<2) at[sites]=i;
        ++sites;
    }
    if (sites!=2) { printf("Job manager: release not hooked (%d release call sites, 2 expected)\n",sites); return; }
    for (int n=0;n<2;++n) {
        const int32_t to=(int32_t)((int64_t)(uintptr_t)t-(int64_t)(uintptr_t)(image+at[n]+5));
        memcpy(image+at[n]+1,&to,4);
    }
    job_release_sites[0]=(int64_t)at[0]; job_release_sites[1]=(int64_t)at[1];
}
/* The deferred counter free (cf_free_deferred): FreeCounter and WaitForCounterAndFree are the two functions that clear
 * a counter's bit in the pool bitmap (and [reg+rcx*8+0xb00], rax) within 0x200 bytes of their push rbp; mov rbp,rsp.
 * WaitForCounterAndFree first calls the counter wait, then FreeCounter's own first call (the pool lock); FreeCounter's
 * first call is that lock. Their call sites (call or jmp rel32) are re-pointed. The completion's release site (the one
 * with the completion's lock xadd [reg+0x20] just before) marks a worker's job-free point. */
/* mov edi,0xd50 within the first n bytes (1.00's manager lock helpers) */
static int cf_has(const unsigned char *p, size_t n) {
    for (size_t i=0;i+5<=n;++i) if (p[i]==0xbf && p[i+1]==0x50 && p[i+2]==0x0d && !p[i+3] && !p[i+4]) return 1;
    return 0;
}
static int install_counter_free_checked(uint64_t image_size, const Segment *segments, uint64_t ns);
static void install_counter_free(uint64_t image_size, const Segment *segments, uint64_t ns) {
#ifdef _WIN32
    /* The call sites below are found by their bytes: each must be an instruction of the game's code. */
    RedZoneSegment *loaded=calloc(ns ? ns : 1,sizeof(*loaded));
    if (!loaded) { printf("Job counters: freed at once (out of memory)\n"); return; }
    for (uint64_t s=0;s<ns;++s) loaded[s]=(RedZoneSegment){segments[s].address,segments[s].size,segments[s].flags};
    const int table=red_zone_code_open(image,image_size,loaded,ns);
    free(loaded);
    if (!table) { red_zone_code_close(); printf("Job counters: freed at once (no function table to check the call sites)\n"); return; }
#endif
    install_counter_free_checked(image_size,segments,ns);
#ifdef _WIN32
    red_zone_code_close();
#endif
}
/* A call site found by its bytes: in an executable segment, and (Windows) an instruction start of a listed function.
 * -1: not code at all (skipped), 0: in code but not an instruction start (the deferral is refused), 1: a call. */
static int cf_site_kind(uint64_t at, const Segment *segments, uint64_t ns) {
    int code=0;
    for (uint64_t s=0;s<ns;++s)
        if ((segments[s].flags&1) && at-segments[s].address<segments[s].size && segments[s].size-(at-segments[s].address)>=5) code=1;
    if (!code) return -1;
#ifdef _WIN32
    return red_zone_code_start(at);
#else
    return 1;
#endif
}
static int install_counter_free_checked(uint64_t image_size, const Segment *segments, uint64_t ns) {
    if (!cf_want) { printf("Job counters: freed at once (BB_COUNTER_FREE=0)\n"); return 0; }
    if (!job_layout_ok || job_release_sites[0]<0) { printf("Job counters: freed at once (job manager layout not confirmed)\n"); return 0; }
    if (!job_idle_hooked) { printf("Job counters: freed at once (the workers' idle check is not hooked)\n"); return 0; }
    int64_t fns[4]; int nf=0;
    for (uint64_t i=0x200;i+8<=image_size;++i) {
        const unsigned char *c=image+i;
        if (c[0]!=0x21 || c[1]!=0x84 || c[3]!=0x00 || c[4]!=0x0b || c[5]!=0x00 || c[6]!=0x00) continue;
        int64_t p=-1;
        for (int64_t k=(int64_t)i-4;k>(int64_t)i-0x200;--k) if (!memcmp(image+k,"\x55\x48\x89\xe5",4)) { p=k; break; }
        if (p<0) continue;
        int dup=0; for (int n=0;n<nf;++n) dup|=fns[n]==p;
        if (!dup && nf<4) fns[nf++]=p;
    }
    if (nf!=2) { printf("Job counters: freed at once (%d pool free functions, 2 expected)\n",nf); return 0; }
    /* the first two rel32 calls of each (within 0x40 bytes of the start) */
    int64_t first[2][2]={{-1,-1},{-1,-1}};
    for (int f=0;f<2;++f) {
        int got=0;
        for (int64_t k=fns[f]+4;k<fns[f]+0x60 && got<2;++k) {
            if (image[k]!=0xe8) continue;
            int32_t d; memcpy(&d,image+k+1,4);
            const int64_t t=k+5+d;
            if (t<0 || (uint64_t)t>=image_size) continue;
            first[f][got++]=t;
        }
    }
    int wf=-1;
    if (first[0][1]>=0 && first[0][1]==first[1][0]) wf=0;
    else if (first[1][1]>=0 && first[1][1]==first[0][0]) wf=1;
    if (wf<0) { printf("Job counters: freed at once (FreeCounter / WaitForCounterAndFree not told apart)\n"); return 0; }
    const int64_t fr=fns[1-wf], wfr=fns[wf], wait=first[wf][0];
    /* The worker index's TLS offset global: before the completion, 1.02 has it inline (fs:[0] + [rip+X]), 1.00 calls
     * GetCurrentWorkerThreadIndex (push rbp; mov rbp,rsp; the same) after the job; fs:[0] is gs:[slot] once
     * patch_tcb_loads ran. Exactly one such global, or the free stays the game's. */
    uint64_t tls=0; int tls_n=0;
    {
        int64_t at_comp=-1;
        for (int n=0;n<2 && at_comp<0;++n) {
            const int64_t s=job_release_sites[n];
            for (int b=0x0c;b<=0x30 && s-b>=0;++b) {
                const unsigned char *x=image+s-b;
                if (x[0]==0xf0 && x[1]==0x48 && x[2]==0x0f && x[3]==0xc1 && x[5]==0x20) { at_comp=s; break; }
            }
        }
        for (int64_t k=at_comp-0x900;at_comp>0x900 && k<at_comp;++k) {
            const unsigned char *c=image+k;
            int64_t at=-1;
            if ((c[0]==0x64 || c[0]==0x65) && c[1]==0x48 && c[2]==0x8b && c[3]==0x04 && c[4]==0x25 && c[9]==0x48 && c[10]==0x03 && c[11]==0x05) at=k;
            else if (c[0]==0xe8) {
                int32_t d; memcpy(&d,c+1,4);
                const int64_t t=k+5+d;
                if (t>0 && (uint64_t)t+0x20<image_size && !memcmp(image+t,"\x55\x48\x89\xe5",4)) {
                    const unsigned char *f=image+t+4;
                    if ((f[0]==0x64 || f[0]==0x65) && f[1]==0x48 && f[2]==0x8b && f[3]==0x04 && f[4]==0x25 && f[9]==0x48 && f[10]==0x03 && f[11]==0x05) at=t+4;
                }
            }
            if (at<0) continue;
            int32_t d; memcpy(&d,image+at+12,4);
            const uint64_t x=(uint64_t)(uintptr_t)(image+at+16+d);
            if (x!=tls) { tls=x; ++tls_n; }
        }
    }
    if (tls_n!=1) { printf("Job counters: freed at once (%d worker index globals found, 1 expected)\n",tls_n); return 0; }
    cf_tls_var=tls;
    /* the GPU signal table: the slot processing (mov reg,[base+0x208] ... mov reg,[base+0x200] ... two lock xadd and an
     * xchg within 0x140 bytes), and next to it (within 0x2000 bytes) the one function naming +0x2e0 (the table's spin
     * lock) whose callers enter it with lea rdi,[table]: all of them the same table, or none is used */
    {
        uint64_t table=0; int bad=0, proc=0;
        int64_t lockfns[64]; int nlockfns=0;   /* the functions naming +0x2e0 near a slot processing site */
        for (uint64_t i=0;i+0x140<=image_size && !bad;++i) {
            const unsigned char *x=image+i;
            if (!((x[0]&0xf0)==0x40 && x[1]==0x8b && (x[2]&0xc0)==0x80 && x[3]==0x08 && x[4]==0x02 && !x[5] && !x[6])) continue;
            int has200=0, xadds=0, xchg=0;
            for (int k=0;k+7<0x140;++k) {
                const unsigned char *y=x+k;
                if ((y[0]&0xf0)==0x40 && y[1]==0x8b && (y[2]&0xc0)==0x80 && y[3]==0x00 && y[4]==0x02 && !y[5] && !y[6]) has200=1;
                if (y[0]==0xf0 && y[1]==0x48 && y[2]==0x0f && y[3]==0xc1) ++xadds;
                if (y[0]==0x48 && y[1]==0x87) xchg=1;
            }
            if (!has200 || xadds<2 || !xchg) continue;
            ++proc;
            for (uint64_t a=i>0x2000 ? i-0x2000 : 0;a+4<=i+0x2000 && a+4<=image_size;++a) {
                if (memcmp(image+a,"\xe0\x02\x00\x00",4)) continue;
                int64_t f=-1;
                for (int64_t k=(int64_t)a-1;k>(int64_t)a-0x200 && k>=0;--k) if (!memcmp(image+k,"\x55\x48\x89\xe5",4)) { f=k; break; }
                if (f<0) continue;
                int dup=0; for (int n=0;n<nlockfns;++n) dup|=lockfns[n]==f;
                if (dup) continue;
                if (nlockfns==(int)(sizeof(lockfns)/sizeof(*lockfns))) { bad=1; break; }
                lockfns[nlockfns++]=f;
            }
        }
        /* their callers in one pass over the image (one pass per candidate before: review 2026-11-27 M3) */
        for (uint64_t s=5;s+5<=image_size && nlockfns && !bad;++s) {
            if (image[s]!=0xe8) continue;
            int32_t d; memcpy(&d,image+s+1,4);
            const int64_t to=(int64_t)s+5+d;
            int known=0; for (int n=0;n<nlockfns;++n) known|=lockfns[n]==to;
            if (!known) continue;
            for (int64_t k=(int64_t)s-1;k>(int64_t)s-0x40 && k>=0;--k)
                if (image[k]==0x48 && image[k+1]==0x8d && image[k+2]==0x3d) {
                    int32_t e; memcpy(&e,image+k+3,4);
                    const uint64_t t=(uint64_t)(uintptr_t)(image+k+7+e);
                    if (table && t!=table) bad=1;
                    table=t; break;
                }
        }
        if (proc==1 && !bad && table) cf_gpu_table=table;
        printf("Job counters: GPU counter signals %s (table %#llx, %d slot processing sites)\n",cf_gpu_table ? "checked" : "NOT checked",
               (unsigned long long)(table ? table-(uint64_t)(uintptr_t)image : 0),proc);
    }
    /* the completion's release site */
    int64_t comp=-1;
    for (int n=0;n<2;++n) {
        const int64_t s=job_release_sites[n];
        for (int b=0x0c;b<=0x30 && s-b>=0;++b) {
            const unsigned char *x=image+s-b;
            if (x[0]==0xf0 && x[1]==0x48 && x[2]==0x0f && x[3]==0xc1 && x[5]==0x20) { comp=s; break; }
        }
    }
    if (comp<0) { printf("Job counters: freed at once (the completion's release site not found)\n"); return 0; }
    /* The manager lock +0xd50 the completion takes for its lock xadd and the release, and drops after it: 1.02 calls
     * scePthreadMutexLock / Unlock on manager+0xd50 (add rdi,0xd50; call), 1.00 calls ND's own helpers that name
     * +0xd50 themselves (mov edi,0xd50; add rdi,[manager]). The free calls the same two functions with manager+0xd50
     * (the 1.00 helpers ignore it). */
    int64_t xa=-1;
    for (int b=0x0c;b<=0x30 && xa<0;++b) {
        const unsigned char *x=image+comp-b;
        if (x[0]==0xf0 && x[1]==0x48 && x[2]==0x0f && x[3]==0xc1 && x[5]==0x20) xa=comp-b;
    }
    int64_t lock_t=-1, unlock_t=-1;
    for (int64_t k=xa-5;k>xa-0xd0 && k>=7 && lock_t<0;--k) {
        if (image[k]!=0xe8) continue;
        int32_t d; memcpy(&d,image+k+1,4);
        const int64_t t=k+5+d;
        if (t<0 || (uint64_t)t+0x20>image_size) continue;
        if (!memcmp(image+k-7,"\x48\x81\xc7\x50\x0d\x00\x00",7) || cf_has(image+t,0x20)) lock_t=t;
    }
    for (int64_t k=comp+5;k<comp+0x20 && unlock_t<0;++k) {
        if (image[k]!=0xe8) continue;
        int32_t d; memcpy(&d,image+k+1,4);
        const int64_t t=k+5+d;
        if (t<0 || (uint64_t)t+0x20>image_size) continue;
        if (!memcmp(image+k-7,"\x48\x81\xc7\x50\x0d\x00\x00",7) || cf_has(image+t,0x20)) unlock_t=t;
    }
    if (lock_t<0 || unlock_t<0) { printf("Job counters: freed at once (the manager lock +0xd50 not found at the completion)\n"); return 0; }
    /* The taken job's completion in the worker loop's frame, as the completion reads it right before its lock xadd:
     * 1.02 mov rdi,[rbp+d8] (rbp frame), 1.00 mov rbx,[rsp+d32] (rsp frame). The take: the one call of that same unlock
     * in the worker loop that is followed (within 0x70 bytes) by the test of the taken job's entry (test r15,r15 or
     * test r14,r14; je): the unlock right after the take. */
    /* The load's destination must be the xadd's base register (modrm reg against rm; the xadd is [base+0x20], disp8).
     * In all six releases every path from a store of that frame slot to the completion passes the take, so the value
     * the take publishes is the one the completion lowers (review 2026-11-27 B4, checked on the game code). */
    int frame_rbp=-1, load_reg=-1;
    if (xa>=4 && image[xa-4]==0x48 && image[xa-3]==0x8b && image[xa-2]==0x7d) {
        frame_rbp=1; cf_done_off=(int8_t)image[xa-1]; load_reg=(image[xa-2]>>3)&7;
    } else for (int64_t k=xa-0x40;k<xa;++k)
        if (k>=0 && !memcmp(image+k,"\x48\x8b\x9c\x24",4)) { int32_t d; memcpy(&d,image+k+4,4); frame_rbp=0; cf_done_off=d; load_reg=(image[k+2]>>3)&7; }
    if (frame_rbp>=0 && ((image[xa+4]>>6)!=1 || (image[xa+4]&7)!=load_reg || (image[xa+1]&1))) {
        printf("Job counters: freed at once (the completion's xadd does not lower the counter loaded from the frame)\n");
        return 0;
    }
    int64_t take=-1; int ntake=0;
    for (int64_t k=comp-0x2000;k<comp;++k) {
        if (k<0 || image[k]!=0xe8) continue;
        int32_t d; memcpy(&d,image+k+1,4);
        if (k+5+d!=unlock_t) continue;
        for (int j=0;j<0x70;++j) {
            const unsigned char *x=image+k+5+j;
            if (x[0]==0x4d && x[1]==0x85 && (x[2]==0xff || x[2]==0xf6) && x[3]==0x0f && x[4]==0x84) { take=k; ++ntake; break; }
        }
    }
    if (frame_rbp<0 || ntake!=1) { printf("Job counters: freed at once (the take: %d sites, frame %s)\n",ntake,frame_rbp<0 ? "not found" : "found"); return 0; }
    unsigned char *t=near_image_memory(96);
    if (!t) { printf("Job counters: freed at once (no thunk memory)\n"); return 0; }
    {   /* the take: pass the frame (1.02 rbp, 1.00 the caller's rsp) and go to cf_take_hook */
        unsigned char *k=t+64; int n=0;
        if (frame_rbp) { k[n++]=0x48; k[n++]=0x89; k[n++]=0xee; }                       /* mov rsi, rbp */
        else { k[n++]=0x48; k[n++]=0x8d; k[n++]=0x74; k[n++]=0x24; k[n++]=0x08; }        /* lea rsi, [rsp+8] */
        const uintptr_t h=(uintptr_t)cf_take_hook;
        k[n++]=0x48; k[n++]=0xb8; memcpy(k+n,&h,8); n+=8; k[n++]=0xff; k[n++]=0xe0;      /* movabs rax, cf_take_hook; jmp rax */
    }
    const uintptr_t h1=(uintptr_t)cf_free_hook, h2=(uintptr_t)cf_wait_free_hook, h3=(uintptr_t)cf_alloc_hook, h4=(uintptr_t)cf_runjobs_pool_hook;
    /* AllocateCounter: the function that stamps a new counter's +0x18 with rdtsc (rdtsc; shl rdx,0x20; or rdx,rax;
     * mov [rbx+0x18],rdx), within 0x180 bytes of its push rbp; mov rbp,rsp; exactly one. */
    int64_t al=-1; int nal=0;
    for (uint64_t i=0x180;i+13<=image_size;++i) {
        if (memcmp(image+i,"\x0f\x31\x48\xc1\xe2\x20\x48\x09\xc2\x48\x89\x53\x18",13)) continue;
        int64_t p=-1;
        for (int64_t k=(int64_t)i-4;k>(int64_t)i-0x180;--k) if (!memcmp(image+k,"\x55\x48\x89\xe5",4)) { p=k; break; }
        if (p>=0 && p!=al) { al=p; ++nal; }
    }
    if (nal!=1) { printf("Job counters: freed at once (%d counter allocators found, 1 expected)\n",nal); return 0; }
    cf_alloc_fn=(uint64_t)(uintptr_t)(image+al);
    /* the pool's slot allocator: the calls right after add rdi,0xae0 (manager+0xae0 = the pool), all to one function:
     * one inside AllocateCounter, the others RunJobs' inlined allocation (re-pointed) */
    int64_t pool_fn=-1, rj_site[4]; int nrj=0, npool=0, pool_bad=0;
    for (uint64_t i=7;i+5<=image_size;++i) {
        if (image[i]!=0xe8 || memcmp(image+i-7,"\x48\x81\xc7\xe0\x0a\x00\x00",7)) continue;
        int32_t d; memcpy(&d,image+i+1,4);
        const int64_t t=(int64_t)i+5+d;
        if (pool_fn>=0 && t!=pool_fn) { pool_bad=1; break; }
        pool_fn=t; ++npool;
        if ((int64_t)i>=al && (int64_t)i<al+0x180) continue;
        if (nrj<4) rj_site[nrj]=(int64_t)i;
        ++nrj;
    }
    if (pool_bad || pool_fn<0 || npool!=nrj+1 || nrj<1 || nrj>4) {
        printf("Job counters: freed at once (pool allocator calls: %d, RunJobs sites %d%s)\n",npool,nrj,pool_bad ? ", several targets" : "");
        return 0;
    }
    /* The pool layout cf_flush's own steps use (review 2026-11-27 A3), as FreeCounter's own code has it within 0x200
     * bytes: the pool at manager+0xae0 (lea), the slots' base at +0xc00 (= pool+0x120; mov), the slot index by sar 7
     * (0x80-byte slots), the pool's spin lock taken with lock cmpxchg. */
    {
        const unsigned char *f=image+fr;
        int lea=0, base=0, sar=0, spin=0;
        for (int i=0;i+8<=0x200 && (uint64_t)fr+0x200<=image_size;++i) {
            for (int k=2;k<=3;++k) {
                if (f[i]==0x8d && !memcmp(f+i+k,"\xe0\x0a\x00\x00",4)) lea=1;
                if (f[i]==0x8b && !memcmp(f+i+k,"\x00\x0c\x00\x00",4)) base=1;
            }
            if ((f[i]==0x48 || f[i]==0x49) && f[i+1]==0xc1 && (f[i+2]&0xf8)==0xf8 && f[i+3]==7) sar=1;
            if (f[i]==0xf0 && (f[i+1]&0xf0)==0x40 && f[i+2]==0x0f && f[i+3]==0xb1) spin=1;
        }
        if (!lea || !base || !sar || !spin) {
            printf("Job counters: freed at once (FreeCounter's pool layout not confirmed: pool %d, slots %d, stride %d, spin lock %d)\n",
                   lea,base,sar,spin);
            return 0;
        }
    }
    /* Each RunJobs site holds the pool lock +0xc10 (cf_flush frees by the pool's own steps there): the nearest call
     * before it of AllocateCounter's own pool lock or unlock (the calls around its pool allocation) is the lock, and
     * the nearest after it the unlock. */
    {
        int64_t ap=-1, plock=-1, punlock=-1;
        for (int64_t i=al;i<al+0x180 && ap<0;++i)
            if (image[i]==0xe8 && i>=7 && !memcmp(image+i-7,"\x48\x81\xc7\xe0\x0a\x00\x00",7)) ap=i;
        for (int64_t k=ap-1;ap>0 && k>ap-0x100 && plock<0;--k)
            if (image[k]==0xe8) { int32_t d; memcpy(&d,image+k+1,4); plock=k+5+d; }
        for (int64_t k=ap+5;ap>0 && k<ap+0x100 && punlock<0;++k)
            if (image[k]==0xe8) { int32_t d; memcpy(&d,image+k+1,4); punlock=k+5+d; }
        for (int r=0;r<nrj;++r) {
            int64_t before=-1, after=-1;
            for (int64_t k=rj_site[r]-1;k>rj_site[r]-0x200 && k>=0 && before<0;--k)
                if (image[k]==0xe8) { int32_t d; memcpy(&d,image+k+1,4); if (k+5+d==plock || k+5+d==punlock) before=k+5+d; }
            for (int64_t k=rj_site[r]+5;k<rj_site[r]+0x200 && (uint64_t)k+5<=image_size && after<0;++k)
                if (image[k]==0xe8) { int32_t d; memcpy(&d,image+k+1,4); if (k+5+d==plock || k+5+d==punlock) after=k+5+d; }
            if (plock<0 || punlock<0 || plock==punlock || before!=plock || after!=punlock) {
                printf("Job counters: freed at once (RunJobs' pool allocation at %#" PRIx64 " not inside the pool lock)\n",(uint64_t)rj_site[r]);
                return 0;
            }
        }
    }
    /* The call sites of FreeCounter, WaitForCounterAndFree and AllocateCounter (call or jmp rel32): only in executable
     * segments, and each must be an instruction start (review 2026-11-27 A4: a chance e8/e9 + rel32 in data or
     * inside another instruction would be rewritten). Collected first: one that is not refuses the whole deferral. */
    uint64_t *site_at=NULL; unsigned char *site_which=NULL; size_t nsites=0, site_cap=0; int skipped=0;
    for (uint64_t i=0;i+5<=image_size;++i) {
        if (image[i]!=0xe8 && image[i]!=0xe9) continue;
        int32_t d; memcpy(&d,image+i+1,4);
        const int64_t to=(int64_t)i+5+d;
        const int which=to==fr ? 0 : to==wfr ? 1 : to==al ? 2 : -1;
        if (which<0) continue;
        const int kind=cf_site_kind(i,segments,ns);
        if (kind<0) { ++skipped; continue; }
        if (!kind) {
            printf("Job counters: freed at once (a call of a counter function at %#" PRIx64 " is not an instruction start)\n",i);
            free(site_at); free(site_which); return 0;
        }
        if (nsites==site_cap) {
            site_cap=site_cap ? site_cap*2 : 256;
            uint64_t *a=realloc(site_at,site_cap*sizeof(*a));
            if (a) site_at=a;
            unsigned char *w=a ? realloc(site_which,site_cap) : NULL;
            if (!a || !w) { printf("Job counters: freed at once (out of memory)\n"); free(site_at); free(site_which); return 0; }
            site_which=w;
        }
        site_at[nsites]=i; site_which[nsites++]=(unsigned char)which;
    }
    cf_pool_alloc_fn=(uint64_t)(uintptr_t)(image+pool_fn);
    t[0]=0x48; t[1]=0xb8; memcpy(t+2,&h1,8); t[10]=0xff; t[11]=0xe0;          /* movabs rax, cf_free_hook; jmp rax */
    t[16]=0x48; t[17]=0xb8; memcpy(t+18,&h2,8); t[26]=0xff; t[27]=0xe0;       /* movabs rax, cf_wait_free_hook; jmp rax */
    t[32]=0x48; t[33]=0xb8; memcpy(t+34,&h3,8); t[42]=0xff; t[43]=0xe0;       /* movabs rax, cf_alloc_hook; jmp rax */
    t[48]=0x48; t[49]=0xb8; memcpy(t+50,&h4,8); t[58]=0xff; t[59]=0xe0;       /* movabs rax, cf_runjobs_pool_hook; jmp rax */
    for (int k=0;k<nrj;++k) {
        const int32_t nd=(int32_t)((int64_t)(uintptr_t)(t+48)-(int64_t)(uintptr_t)(image+rj_site[k]+5));
        memcpy(image+rj_site[k]+1,&nd,4);
    }
    cf_free_fn=(uint64_t)(uintptr_t)(image+fr);
    cf_wait_fn=(uint64_t)(uintptr_t)(image+wait);
    cf_completion_ret=(uint64_t)(uintptr_t)(image+comp+5);
    cf_lock_fn=(uintptr_t)(image+lock_t); cf_unlock_fn=(uintptr_t)(image+unlock_t);
    int sites[3]={0,0,0};
    for (size_t n=0;n<nsites;++n) {
        const uint64_t i=site_at[n]; const int which=site_which[n];
        const int32_t nd=(int32_t)((int64_t)(uintptr_t)(t+16*which)-(int64_t)(uintptr_t)(image+i+5));
        memcpy(image+i+1,&nd,4);
        ++sites[which];
    }
    free(site_at); free(site_which);
    if (skipped) printf("Job counters: %d byte matches of a counter call outside the code left as they are\n",skipped);
    {
        const int32_t nd=(int32_t)((int64_t)(uintptr_t)(t+64)-(int64_t)(uintptr_t)(image+take+5));
        memcpy(image+take+1,&nd,4);
    }
    cf_on=1;
    printf("Job counters: the take at %#" PRIx64 " publishes the taken job's completion (frame %s%+lld)\n",(uint64_t)take,
           frame_rbp ? "rbp" : "rsp",(long long)cf_done_off);
    printf("Job counters: freed once no job can still lower them (FreeCounter %#" PRIx64 " %d sites, WaitForCounterAndFree %#"
           PRIx64 " %d sites, AllocateCounter %#" PRIx64 " %d sites, RunJobs' pool allocation %d sites, completion release %#" PRIx64
           "; BB_COUNTER_FREE=0: off)\n",(uint64_t)fr,sites[0],(uint64_t)wfr,sites[1],(uint64_t)al,sites[2],nrj,(uint64_t)comp);
    return 1;
}
/* U2 chapter 21 (convoy): Elena's truck sinks 2-4 m into the snow for ~0.5 s after a bump. The bump
 * plays an animation on the truck by adding a node to its animation blend (US 0x399700, EU 0x102330:
 * node, anim, params). Adding a node copies the params' bool at +0x11 into bit 2 of the previous
 * node's flags as (flag << 2). The play-animation call the convoy uses (US 0xa21b20) never writes
 * that bool: it is whatever was on the stack. With 0x64 there, 0x64 << 2 = 0x90 also sets bit 4 of
 * the previous node, "the reference frame follows the object", so the rail animation that keeps the
 * truck on its rail now takes the truck's own last position as its base each frame and the bump's
 * offsets pile up (traced: flags 0xc8 -> 0xd8 at each sink, 0x64 at +0x11 each time). PS4 stack
 * contents differ (the PS4 version does not sink). Only bit 0 of the bool is used:
 *   and cl, 1; shl cl, 2; and byte [rax+0x80], 0xfb; or [rax+0x80], cl; nop  (same 20 bytes)
 * Builds 102 US and EU. BB_CONVOY_SINK=0: off. */
static void patch_u2_convoy_sink(uint64_t image_size) {
    const char *env=getenv("BB_CONVOY_SINK");
    if (env && env[0]=='0') return;
    /* (mov cl, [r+0x11];) mov dl, [rax+0x80]; shl cl, 2; and dl, 0xfb; or dl, cl; mov [rax+0x80], dl */
    const int64_t at=find_unique_pattern(image_size,"11 8a9080000000 c0e102 80e2fb 08ca 889080000000");
    if (at<0) return; /* not U2, or not unique */
    static const unsigned char code[20]={0x80,0xe1,0x01, 0xc0,0xe1,0x02, 0x80,0xa0,0x80,0x00,0x00,0x00,0xfb,
                                         0x08,0x88,0x80,0x00,0x00,0x00, 0x90};
    memcpy(image+at+1,code,sizeof(code));
    printf("Convoy sink: animation node flag uses only bit 0 of its bool (%#" PRIx64 ")\n",(uint64_t)at+1);
}
/* Package loads that wait a whole second (U1/U2 boot: particle.pak, hud.pak ~3-4 s each). The package
 * manager's blocking load (package-mgr.cpp; the loop that ends with ReleaseLoadedVramPages) repeats
 * sceKernelUsleep(1000); the VRAM manager's update (it moves at most 5 MB, three 2 MB pages, per call);
 * ConsumeData(time slice 1.0 s); release the pages the update finished. ConsumeData returns early when it
 * waits for file data, but once all of the package's data is read and pages still wait for the VRAM
 * manager, it polls until the slice is over: only the caller's next update frees them. On the PS4 the
 * disc/HDD reads take longer than the updates, so few pages queue up and the slice rarely runs out; here
 * the whole file is read in a few ms, 10-20 pages queue, and every three of them cost a full second
 * (traced: U2 hud.pak, 3 pages per 1.0 s step, ~4 s). The slice the loop passes becomes one PS4 frame
 * (1/60 s): the same loop, the same order of work; it only gets back to the update sooner. The game's
 * per-frame package streaming already calls ConsumeData with short slices. Found by its code (all six
 * releases): the float load right before the ConsumeData call that precedes the "ReleaseLoadedVramPages"
 * assertion, loading 1.0f. BB_LOAD_SLICE_MS=<ms> (diagnosis) other value, 0: off. */
static void patch_package_load_slice(uint64_t image_size) {
    const char *env=getenv("BB_LOAD_SLICE_MS");
    const float slice=env ? (float)atof(env)/1000.0f : 1.0f/60.0f;
    if (env && !(slice>0.0f)) return;
    static const char name[]="ReleaseLoadedVramPages";
    int64_t text=-1;
    for (uint64_t i=0;i+sizeof(name)<=image_size;++i)
        if (image[i]=='R' && !memcmp(image+i,name,sizeof(name))) { text=(int64_t)i; break; }
    if (text<0) return; /* not a Naughty Dog engine game */
    int64_t site=-1; int sites=0;
    for (uint64_t i=0;i+7<=image_size;++i) {
        /* lea r64, [rip+disp32] to the name */
        if ((image[i]!=0x48 && image[i]!=0x4c) || image[i+1]!=0x8d || (image[i+2]&0xc7)!=0x05) continue;
        int32_t disp; memcpy(&disp,image+i+3,4);
        if ((int64_t)i+7+disp!=text) continue;
        /* vmovss xmm0, [rip+disp32]; call rel32 within 0x180 bytes before it, the float 1.0 */
        for (uint64_t o=i>0x180 ? i-0x180 : 0;o+13<=i;++o) {
            if (image[o]!=0xc5 || image[o+1]!=0xfa || image[o+2]!=0x10 || image[o+3]!=0x05 || image[o+8]!=0xe8) continue;
            int32_t d; memcpy(&d,image+o+4,4);
            const int64_t t=(int64_t)o+8+d;
            float v; if (t<0 || (uint64_t)t+4>image_size) continue;
            memcpy(&v,image+t,4);
            if (v!=1.0f) continue;
            if (site!=(int64_t)o) { site=(int64_t)o; ++sites; }
        }
    }
    if (sites!=1) { printf("Package loads: blocking-load time slice %s, not patched\n",sites ? "not unique" : "not found"); return; }
    float *value=(float *)near_image_memory(64);
    if (!value) { printf("Package loads: no memory near the image, not patched\n"); return; }
    *value=slice;
    const int64_t rel=(int64_t)(uintptr_t)value-(int64_t)(uintptr_t)(image+site+8);
    if (rel!=(int32_t)rel) { printf("Package loads: slice out of reach, not patched\n"); return; }
    const int32_t disp=(int32_t)rel;
    memcpy(image+site+4,&disp,4);
    printf("Package loads: blocking-load time slice 1 s -> %.1f ms (%#" PRIx64 ")\n",slice*1000.0f,(uint64_t)site);
}
/* Restarts the game through run.sh (the settings menu: a new render resolution is a patch
 * applied at start). Descriptors are closed first so the old GPU device and its memory are
 * released before the new process opens its own. */
void runtime_restart(void) {
    fflush(NULL);
#ifdef _WIN32
    /* run.py sets BB_RESTART_COMMAND: the launch command line, started again (new patches). */
    const char *command=getenv("BB_RESTART_COMMAND");
    puts("Runtime: restarting through run.py");
    if (!command || !*command) { fputs("runtime_restart: BB_RESTART_COMMAND is not set\n",stderr); _exit(1); }
    char *line=_strdup(command);
    /* Same output handles: a launcher reading the game's log keeps reading the new launch. */
    STARTUPINFOA startup={.cb=sizeof(startup),.dwFlags=STARTF_USESTDHANDLES,
                          .hStdInput=GetStdHandle(STD_INPUT_HANDLE),.hStdOutput=GetStdHandle(STD_OUTPUT_HANDLE),
                          .hStdError=GetStdHandle(STD_ERROR_HANDLE)};
    PROCESS_INFORMATION process;
    if (!line || !CreateProcessA(NULL,line,NULL,NULL,TRUE,0,NULL,NULL,&startup,&process)) {
        fprintf(stderr,"runtime_restart: CreateProcess failed (%lu)\n",GetLastError()); _exit(1);
    }
    CloseHandle(process.hThread); CloseHandle(process.hProcess);
    /* The new launch waits for this process's GPU device to go away (run.py --after). */
    TerminateProcess(GetCurrentProcess(),0);
#else
    puts("Runtime: restarting through run.sh");
    syscall(SYS_close_range, 3u, ~0u, 0u);
    execlp("bash", "bash", "run.sh", (char *)NULL);
    perror("runtime_restart: exec");
    _exit(1);
#endif
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
#ifndef _WIN32
    /* Keep host heap objects handed to the guest (thread handles, TLS) in the
       non-PIE brk heap, i.e. below 1 TiB: the guest packs pointers into 40 bits. */
    mallopt(M_ARENA_MAX,1);
    mallopt(M_MMAP_THRESHOLD,32*1024*1024);
#endif
    if (argc == 2 && !strcmp(argv[1], "--vulkan-only")) return vulkan_smoke();
    if (argc == 2 && !strcmp(argv[1], "--controller-info")) return runtime_pad_tool(0,NULL,100);
    if (argc == 3 && !strcmp(argv[1], "--controller-watch")) return runtime_pad_tool(2,argv[2],0);
    if (argc == 3 && !strcmp(argv[1], "--controller-test"))
        return runtime_pad_tool(1,NULL,atoi(argv[2]));
    if (argc == 4 && !strcmp(argv[1], "--controller-test"))
        return runtime_pad_tool(1,argv[2],atoi(argv[3]));
    check_cpu();
#ifdef _WIN32
    /* The PS4 user range must stay free of host allocations (GPU driver, heaps), and the guest
     * TCB needs one of the 64 TEB TLS slots before DLLs (Vulkan drivers) take them. */
    runtime_memory_reserve();
    runtime_thread_tcb_offset();
#endif
    int cpu_only = 0, strict_imports = 0, list_missing = 0;
    unsigned timeout_seconds = 10;
    const char *content_profile=NULL, *app0=NULL, *user_dir=NULL, *patch_file=NULL, *guest_argv_file=NULL, *trophy_dir=NULL;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--cpu-only")) cpu_only = 1;
        else if (!strcmp(argv[i], "--strict-imports")) strict_imports = 1;
        else if (!strcmp(argv[i], "--list-missing")) list_missing = 1;
        else if (!strcmp(argv[i], "--content-profile") && i+1<argc) content_profile=argv[++i];
        else if (!strcmp(argv[i], "--app0") && i+1<argc) app0=argv[++i];
        else if (!strcmp(argv[i], "--user") && i+1<argc) user_dir=argv[++i];
        else if (!strcmp(argv[i], "--patches") && i+1<argc) patch_file=argv[++i];
        else if (!strcmp(argv[i], "--guest-argv") && i+1<argc) guest_argv_file=argv[++i];
        else if (!strcmp(argv[i], "--trophies") && i+1<argc) trophy_dir=argv[++i];
        else if (!strcmp(argv[i], "--timeout") && i+1<argc) timeout_seconds=(unsigned)strtoul(argv[++i],NULL,10);
        else { fprintf(stderr, "Unknown option: %s\n", argv[i]); return 1; }
    }
    if (argc < 2) {
        fprintf(stderr, "Usage: %s boot.bin [options] | --vulkan-only | --controller-info | --controller-test [id] 0..100 | --controller-watch id\n", argv[0]);
        return 1;
    }
    if (content_profile) {
        FILE *profile=fopen(content_profile,"rb");
        unsigned char data[28];
        if (!profile) fail("cannot open content profile");
        if (fread(data,1,sizeof(data),profile)!=sizeof(data) || fgetc(profile)!=EOF || memcmp(data,"BBCONT01",8)) fail("invalid content profile");
        fclose(profile);
        uint32_t values[5];
        for (unsigned i=0;i<5;++i) {
            unsigned char *p=data+8+i*4;
            values[i]=(uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
        }
        runtime_content_configure(values);
    }
    if (app0) {
        runtime_file_configure(app0, user_dir ? user_dir : "user");
#ifdef _WIN32
        crash_dump_configure(user_dir ? user_dir : "user");
#endif
        char sfo[4096], id[16]="";
        snprintf(sfo,sizeof(sfo),"%s/sce_sys/param.sfo",app0);
        if (sfo_value(sfo,"INSTALL_DIR_SAVEDATA",id,sizeof(id),NULL) || sfo_value(sfo,"TITLE_ID",id,sizeof(id),NULL))
            runtime_savedata_configure(id);
        char serial[16]="", title[128]="", version[16]="";
        sfo_value(sfo,"TITLE_ID",serial,sizeof(serial),NULL);
        sfo_value(sfo,"TITLE",title,sizeof(title),NULL);
        sfo_value(sfo,"APP_VER",version,sizeof(version),NULL);
        bbnet_configure(app0,serial,title,version);
    }
    if (trophy_dir) runtime_trophy_configure(trophy_dir);
    bbgpu_register_kernel();
#ifdef _WIN32
    SYSTEM_INFO system_info; GetSystemInfo(&system_info); page_size = system_info.dwPageSize;
    AddVectoredExceptionHandler(1, vectored_fault);
    SetUnhandledExceptionFilter(unhandled_fault);
    if (getenv("BB_STRICT_HANDLES")) {
        PROCESS_MITIGATION_STRICT_HANDLE_CHECK_POLICY strict={0};
        strict.RaiseExceptionOnInvalidHandleReference=1;
        strict.HandleExceptionsPermanentlyEnabled=1;
        if (!SetProcessMitigationPolicy(ProcessStrictHandleCheckPolicy,&strict,sizeof(strict)))
            fprintf(stderr,"BB_STRICT_HANDLES: policy not set (%lu)\n",GetLastError());
    }
    (void)timeout_seconds; /* no watchdog on Windows */
#else
    page_size = (size_t)sysconf(_SC_PAGESIZE);
    struct sigaction sa = {0}; sa.sa_sigaction = fault; sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGTRAP, &sa, NULL);
    Dl_info self_info;
    if (dladdr((void *)main,&self_info)) exe_base=(uintptr_t)self_info.dli_fbase;
    struct sigaction dump = {0}; dump.sa_sigaction = thread_dump; dump.sa_flags = SA_SIGINFO|SA_RESTART;
    sigemptyset(&dump.sa_mask); sigaction(SIGUSR2, &dump, NULL);
    struct sigaction alarm_action = {0}; alarm_action.sa_sigaction = watchdog; alarm_action.sa_flags = SA_SIGINFO;
    sigemptyset(&alarm_action.sa_mask); sigaction(SIGALRM, &alarm_action, NULL);
    alarm(timeout_seconds); /* 0 disables the watchdog */
#endif
    FILE *f = fopen(argv[1], "rb");
    if (!f) fail("cannot open boot file; run prepare.py first");
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || (memcmp(magic, "BBPROBE1", 8) && memcmp(magic, "BBPROBE2", 8) && memcmp(magic,"BBPROBE3",8) && memcmp(magic,"BBPROBE4",8) && memcmp(magic,"BBPROBE5",8))) fail("bad boot file signature");
    uint64_t size = read64(f), entry = read64(f), ns = read64(f), nr = read64(f);
    import_count = read64(f);
    uint64_t capabilities = memcmp(magic, "BBPROBE1", 8) ? read64(f) : 0;
    if (capabilities & ~UINT64_C(1)) fail("unknown runtime capabilities");
    runtime_start(strict_imports ? 0 : capabilities);
    if (!size || size > 512*1024*1024 || entry >= size || !ns || ns > 64 || nr > 1000000 || import_count > 100000)
        fail("boot file limits exceeded");
    int multi=!memcmp(magic,"BBPROBE5",8);
    int linked=!memcmp(magic,"BBPROBE3",8) || !memcmp(magic,"BBPROBE4",8) || multi;
    int native_libc=linked && !strict_imports && (capabilities&1);
    uint64_t main_tls[4]={0};
    uint64_t nb=0,procparam=0;
    uint64_t *bindings=calloc(import_count ? import_count : 1,sizeof(*bindings));
    uint64_t *binding_kinds=calloc(import_count ? import_count : 1,sizeof(*binding_kinds));
    if (!bindings || !binding_kinds) fail("allocation failed");
    if (multi) {
        /* BBPROBE5: procparam, eboot TLS, module table, bindings (link_modules.py). */
        procparam=read64(f);
        for (int i=0;i<4;++i) main_tls[i]=read64(f);
        module_count=read64(f);
        if (!module_count || module_count>sizeof(modules)/sizeof(*modules)) fail("invalid module count");
        for (uint64_t m=0;m<module_count;++m) {
            LinkedModule *x=&modules[m];
            x->base=read64(f); x->size=read64(f); x->init=read64(f); x->tls_address=read64(f);
            x->tls_memsz=read64(f); x->tls_filesz=read64(f); x->tls_module=read64(f);
        }
        nb=read64(f);
    } else if (linked) {
        LinkedModule *x=&modules[0];
        module_count=1;
        x->base=read64(f); x->size=read64(f); x->init=read64(f);
        x->tls_address=read64(f); x->tls_memsz=read64(f); x->tls_filesz=read64(f); x->tls_module=2; nb=read64(f);
        procparam=read64(f);
        if (!memcmp(magic,"BBPROBE4",8)) for (int i=0;i<4;++i) main_tls[i]=read64(f);
    }
    if (linked) {
        if (main_tls[1]>main_tls[2] || main_tls[2]>1024*1024 || main_tls[0]>size ||
            main_tls[1]>size-main_tls[0] || (main_tls[3] & (main_tls[3]-1)) || main_tls[3]>4096)
            fail("invalid eboot TLS metadata");
        for (uint64_t m=0;m<module_count;++m) {
            LinkedModule *x=&modules[m];
            if (x->base>=size || !x->size || x->size>size-x->base || x->init<x->base || x->init-x->base>=x->size ||
                (x->tls_module && (x->tls_address>=size || x->tls_memsz>size-x->tls_address || x->tls_memsz>1024*1024 ||
                                   x->tls_filesz>x->tls_memsz || x->tls_module<2 || x->tls_module>7)))
                fail("invalid linked module metadata");
        }
        if (nb>import_count) fail("invalid binding count");
        for (uint64_t i=0;i<nb;++i) {
            uint64_t index=read64(f),address=read64(f),kind=read64(f);
            int inside=0;
            for (uint64_t m=0;m<module_count;++m)
                if (address>=modules[m].base && address-modules[m].base<modules[m].size) inside=1;
            if (index>=import_count || !inside || (kind!=1 && kind!=2) || bindings[index]) fail("invalid native binding");
            bindings[index]=address; binding_kinds[index]=kind;
        }
    }
    Segment *segments = calloc(ns, sizeof(*segments));
    Reloc *relocs = calloc(nr ? nr : 1, sizeof(*relocs));
    names = calloc(import_count ? import_count : 1, sizeof(*names));
    if (!segments || !relocs || !names) fail("allocation failed");
    for (uint64_t i = 0; i < ns; ++i) {
        segments[i].address = read64(f);
        segments[i].size = read64(f);
        segments[i].flags = read64(f);
        if (segments[i].address > size || segments[i].size > size - segments[i].address ||
            segments[i].address % page_size || segments[i].flags > 7) fail("bad segment");
    }
    if (fread(names, 128, import_count, f) != import_count) fail("truncated import names");
    for (uint64_t i = 0; i < import_count; ++i)
        if (!memchr(names[i], 0, 128)) fail("unterminated import name");
    for (uint64_t i = 0; i < nr; ++i) {
        relocs[i].target = read64(f);
        relocs[i].kind = read64(f);
        relocs[i].value = read64(f);
        relocs[i].addend = read64(f);
        if (!mapped(segments, ns, relocs[i].target, 8) || relocs[i].kind > 2 ||
            (relocs[i].kind && relocs[i].value >= import_count) ||
            (relocs[i].kind != 2 && relocs[i].addend) || relocs[i].addend >= page_size) fail("bad relocation");
    }
    for (uint64_t m=0;m<module_count;++m)
        if (!mapped(segments,ns,modules[m].init,1) || (modules[m].tls_module && !mapped(segments,ns,modules[m].tls_address,modules[m].tls_memsz)))
            fail("unmapped module metadata");
    if (module_count && !mapped(segments,ns,procparam,64)) fail("unmapped procparam");
    for (uint64_t i=0;i<import_count;++i) {
        if (!bindings[i]) continue;
        if (!mapped(segments,ns,bindings[i],1)) fail("unmapped native export");
        if (binding_kinds[i]==1) {
            int executable=0;
            for (uint64_t s=0;s<ns;++s)
                if ((segments[s].flags&1) && bindings[i]>=segments[s].address &&
                    bindings[i]-segments[s].address<segments[s].size) executable=1;
            if (!executable) fail("native function is not executable");
        }
    }
    if (list_missing) {
        unsigned char *kinds=calloc(import_count ? import_count : 1,1);
        if (!kinds) fail("allocation failed");
        for (uint64_t i=0;i<nr;++i) if (relocs[i].kind) kinds[relocs[i].value]=(unsigned char)relocs[i].kind;
        uint64_t missing=0;
        for (uint64_t i=0;i<import_count;++i) {
            if (!kinds[i] || runtime_resolve(names[i],kinds[i]==2) || (native_libc && bindings[i])) continue;
            const char *symbol=runtime_symbol(names[i]);
            printf("missing %s %s%s\n",names[i],symbol ? symbol : "?",kinds[i]==2 ? " (data)" : "");
            ++missing;
        }
        printf("%" PRIu64 " of %" PRIu64 " imports missing\n",missing,import_count);
        return missing ? 20 : 0;
    }
    image = runtime_image_map(round_page(size), PROT_READ | PROT_WRITE);
    if (!image) image = allocate(round_page(size));
#ifdef _WIN32
    red_zone_reserve(image, round_page(size)); /* before bbgpu_init: the driver's allocations may fill its reach */
#endif
    if (fread(image, 1, size, f) != size || fgetc(f) != EOF) fail("incorrect memory image size");
    fclose(f);
    if (!cpu_only) {
        char title[128]="Bloodborne", serial[16]="UNKNOWN", sfo[4096];
        uint32_t attributes=0;
        snprintf(sfo,sizeof(sfo),"%s/sce_sys/param.sfo",app0 ? app0 : ".");
        sfo_value(sfo,"TITLE",title,sizeof(title),NULL);
        sfo_value(sfo,"TITLE_ID",serial,sizeof(serial),NULL);
        sfo_value(sfo,"ATTRIBUTE",NULL,0,&attributes);
        uint64_t sdk=0;
        if (procparam) memcpy(&sdk,image+procparam+16,8); /* procparam: size, magic, count, sdk_version */
        BbGpuConfig gpu={title,serial,user_dir ? user_dir : "user",(uint32_t)sdk,attributes,1920,1080};
        gpu_enabled=1; /* page tracking starts while the rasterizer registers guest memory */
        if (bbgpu_init(&gpu)) fail("GPU initialization failed");
        printf("GPU: window and Vulkan presenter ready; SDK 0x%08x, %u HLE symbols\n",(unsigned)sdk,bbgpu_symbol_count());
    }
    unsigned char *traps = allocate(round_page((import_count + 1) * 32));
    unsigned char *data_traps = allocate((import_count + 1) * page_size);
    protect(data_traps, (import_count + 1) * page_size, 0);
    for (uint64_t i = 0; i < import_count; ++i) {
        unsigned char *t = traps + i * 32;
        /* SysV: mov edi, index; movabs rax, handler; jmp rax. No fake return values. */
        uint32_t index = (uint32_t)i;
        uintptr_t handler = (uintptr_t)unresolved;
        t[0] = 0x48; t[1] = 0x89; t[2] = 0xfe; /* mov rsi,rdi: preserve arg0 */
        t[3] = 0xbf; memcpy(t + 4, &index, 4);
        t[8] = 0x48; t[9] = 0xb8; memcpy(t + 10, &handler, 8);
        t[18] = 0xff; t[19] = 0xe0;
    }
    for (uint64_t i = 0; i < nr; ++i) {
        uintptr_t value = relocs[i].kind == 2 ? (uintptr_t)(data_traps + page_size * relocs[i].value + relocs[i].addend)
                        : relocs[i].kind == 1 ? (uintptr_t)(traps + 32 * relocs[i].value)
                        : (uintptr_t)image + relocs[i].value;
        if (relocs[i].kind) {
            uintptr_t resolved = runtime_resolve(names[relocs[i].value], relocs[i].kind == 2);
            if (resolved) value = resolved + relocs[i].addend;
            else if (native_libc && bindings[relocs[i].value]) {
                uint64_t address=bindings[relocs[i].value];
                if (binding_kinds[relocs[i].value]!=relocs[i].kind || !mapped(segments,ns,address,relocs[i].addend+1)) fail("native export kind/range mismatch");
                value=(uintptr_t)image+address+relocs[i].addend;
            }
        }
        memcpy(image + relocs[i].target, &value, 8);
    }
    if (patch_file) apply_patches(patch_file, segments, ns, relocs, nr);
    install_guest_hooks(segments, ns);
    {
        uint64_t image_end=0;
        for (uint64_t s=0;s<ns;++s) if (segments[s].address+segments[s].size>image_end) image_end=segments[s].address+segments[s].size;
        install_game_callbacks(segments, ns, image_end);
        patch_intern_string_length(segments, ns);
        install_job_idle_hook(image_end);
        patch_eop_tick_wait(image_end);
        patch_job_sleep(image_end);
        install_job_release_hook(image_end);
        install_counter_free(image_end, segments, ns);
        patch_job_lock_wait(image_end);
        patch_u1_sticky(image_end);
        runtime_display_patch(image, image_end);
        patch_u2_convoy_sink(image_end);
        patch_package_load_slice(image_end);
        patch_job_descriptor_guard(image_end);
    }
#ifdef _WIN32
    printf("Guest TCB loads redirected to the TEB TLS slot: %" PRIu64 "\n", patch_tcb_loads(segments, ns));
    /* Last code patch: Windows exception frames and the red zone of leaf functions (red_zone.c). */
    {
        RedZoneSegment *loaded=calloc(ns ? ns : 1,sizeof(*loaded));
        if (!loaded) fail("allocation failed");
        for (uint64_t s=0;s<ns;++s) loaded[s]=(RedZoneSegment){segments[s].address,segments[s].size,segments[s].flags};
        red_zone_patch(image, size, loaded, ns);
        free(loaded);
    }
#endif
    {
        uint64_t code[64][2];
        size_t n=0;
        for (uint64_t s=0;s<ns;++s)
            if (segments[s].flags&1) { code[n][0]=segments[s].address; code[n][1]=segments[s].size; ++n; }
        cpu_patch_image(image, size, (const uint64_t (*)[2])code, n);
    }
    protect(traps, round_page((import_count + 1) * 32), 5);
    protect(image, round_page(size), 0);
    int executable_entry = 0;
    for (uint64_t i = 0; i < ns; ++i) {
        protect(image + segments[i].address, round_page(segments[i].size), (unsigned)segments[i].flags);
        if ((segments[i].flags & 1) && entry >= segments[i].address && entry - segments[i].address < segments[i].size)
            executable_entry = 1;
    }
    if (!executable_entry) fail("entry is not executable");
    printf("Mapped %" PRIu64 " bytes, %" PRIu64 " segments; applied %" PRIu64 " relocations\n", size, ns, nr);
    printf("Guest image at %p\n", (void *)image);
    if (native_libc) {
        for (uint64_t m=0;m<module_count;++m) {
            int init_executable=0;
            for (uint64_t i=0;i<ns;++i)
                if ((segments[i].flags&1) && modules[m].init>=segments[i].address && modules[m].init-segments[i].address<segments[i].size) init_executable=1;
            if (!init_executable) fail("module init is not executable");
            if (modules[m].tls_module)
                runtime_set_module_tls(modules[m].tls_module,image+modules[m].tls_address,modules[m].tls_filesz,modules[m].tls_memsz);
        }
        runtime_set_main_tls(image+main_tls[0],main_tls[1],main_tls[2],main_tls[3]);
        runtime_thread_attach_main();
        runtime_set_procparam(image+procparam);
        runtime_set_guest_fpu();
        /* Dependencies start in link order (libc first), as the PS4 dynamic linker does. */
        for (uint64_t m=0;m<module_count;++m) {
            printf("Starting linked module %" PRIu64 " at image offset 0x%" PRIx64 "; native bindings=%" PRIu64 "\n",m,modules[m].init,nb);
            typedef int (ABI *ModuleInit)(uint64_t,void *,void *);
            int result=((ModuleInit)(image+modules[m].init))(0,NULL,NULL);
            printf("Module %" PRIu64 " initializer returned %d\n",m,result);
            if (result) fail("module initializer failed");
        }
    }
    printf("Entering original x86-64 code at guest offset 0x%" PRIx64 "\n", entry);
    entered_game=1;
#ifdef _WIN32
    if (getenv("BB_WATCH")) CloseHandle(CreateThread(NULL,0,watch_thread,getenv("BB_WATCH"),0,NULL));
#endif
    /* argv: the executable and, after sceSystemServiceLoadExec, the arguments it was given
     * (--guest-argv: one per line, the guest path first). The caller's list is argv as is, its
     * first element argv[0] (execve): the collection menu passes "eboot.bin"
     * "ispartofuccollection", and U2 took an "eboot.bin" in argv[1] for an option and stayed
     * on a grey screen. The path is argv[0] only when no arguments were given. */
    struct { uint64_t argc; const char *argv[34]; } params = {1, {"/app0/eboot.bin", NULL}};
    if (guest_argv_file) {
        FILE *list=fopen(guest_argv_file,"rb");
        static char lines[33][1024];
        uint64_t n=0;
        while (list && n<33 && fgets(lines[n],sizeof(lines[n]),list)) {
            lines[n][strcspn(lines[n],"\r\n")]=0;
            params.argv[n]=lines[n]; ++n;
        }
        if (list) fclose(list);
        if (n>1) {
            for (uint64_t i=1;i<n;++i) params.argv[i-1]=lines[i];
            params.argc=n-1; params.argv[n-1]=NULL;
        } else if (n) { params.argc=1; params.argv[1]=NULL; }
        printf("Guest argv: %s (+%" PRIu64 " arguments)\n",params.argv[0],params.argc-1);
    }
#ifdef _WIN32
    typedef void (ABI *Entry)(void *, void (ABI *)(void));
    ((Entry)(image + entry))(&params, guest_exit);
#else
    /* The guest main thread runs on a stack below 1 TiB like PS4 stacks. */
    enum { MAIN_STACK=8*1024*1024 };
    unsigned char *stack=runtime_low_map(MAIN_STACK,PROT_READ|PROT_WRITE);
    if (!stack) fail("cannot allocate guest main stack");
    enter_on_stack(image+entry,&params,(void *)guest_exit,stack+MAIN_STACK-64);
#endif
    fail("entry unexpectedly returned");
}
