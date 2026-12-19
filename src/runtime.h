#ifndef BB_RUNTIME_H
#define BB_RUNTIME_H
#include <stdint.h>
#include <stddef.h>
#ifdef _WIN32
#include "compat_win.h"
/* No signals on Windows: the exception handler resumes the thread in bb_longjmp
 * (gpu/shim/bbport_toggles.h uses the same buffer type). */
typedef bb_jmp_buf sigjmp_buf;
#define sigsetjmp(buffer, save) bb_setjmp(buffer)
#else
#include <setjmp.h>
#endif
/* Recovery point for speculative guest memory reads on this thread (probe.c fault handler). */
extern __thread sigjmp_buf *runtime_fault_recover;
/* Restarts the game (in-game settings menu, render resolution change). */
void runtime_restart(void);
/* BB_GAME_RES: rewrites the display configuration the game initializes (runtime_display.c). */
void runtime_display_patch(unsigned char *image, uint64_t image_size);
#define ABI __attribute__((sysv_abi))
typedef void (ABI *GuestCallback)(void);
void runtime_start(uint64_t capabilities);
uintptr_t runtime_resolve(const char *name, int is_data);
void runtime_report(void);
void runtime_finalize(void *dso);
uintptr_t runtime_mutex_resolve(const char *name);
void runtime_mutex_report(void);
uintptr_t runtime_memory_resolve(const char *name);
void runtime_memory_report(void);
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
/* Ends the process: log flushed, shader cache saved, no destructors and (Windows) no DLL detach
 * code (TerminateProcess; ExitProcess could hang in libsrt's detach, and exit()'s destructors
 * waited for the GPU). Every exit of the game and every STOP go through it. */
__attribute__((noreturn)) void runtime_quit(int code);
const char *runtime_import_name(const char *name);
uintptr_t runtime_rwlock_resolve(const char *name);
void runtime_rwlock_report(void);
void runtime_set_libc_tls(const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_module_tls(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_procparam(void *param);
void **runtime_application_heap_api(void);
uintptr_t runtime_thread_resolve(const char *name);
void runtime_thread_report(void);
void runtime_set_main_tls(const void *data, uint64_t filesz, uint64_t memsz, uint64_t align);
void runtime_thread_attach_main(void);
int32_t *runtime_errno(void);
uintptr_t runtime_sema_resolve(const char *name);
void runtime_sema_report(void);
unsigned runtime_sema_waiters(uint32_t id);
uintptr_t runtime_time_resolve(const char *name);
void runtime_content_configure(const uint32_t values[5]);
uintptr_t runtime_content_resolve(const char *name);
void runtime_content_report(void);
typedef struct { const char *name; void *function; } RuntimeExport;
#define RUNTIME_LOOKUP(table, nid) runtime_lookup(table, sizeof(table)/sizeof(*(table)), nid)
const char *runtime_symbol(const char *nid);
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid);
uintptr_t runtime_kernel_resolve(const char *name);
uintptr_t runtime_file_resolve(const char *name);
uintptr_t runtime_services_resolve(const char *name);
void runtime_file_report(void);
void runtime_file_configure(const char *app0, const char *user);
int runtime_file_mount(const char *guest, const char *host);
void runtime_file_unmount(const char *guest);
int runtime_file_translate(const char *guest, char *out, size_t size);
int64_t runtime_file_open(const char *path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void *buffer, uint64_t size);
int64_t runtime_file_pread(int fd, void *buffer, uint64_t size, int64_t offset);
int64_t runtime_file_write(int fd, const void *buffer, uint64_t size);
int64_t runtime_file_lseek(int fd, int64_t offset, int whence);
int64_t runtime_file_stat(const char *path, void *guest_stat);
int64_t runtime_file_fstat(int fd, void *guest_stat);
int64_t runtime_file_getdents(int fd, char *buffer, uint64_t size, int64_t *base);
void runtime_thread_keys_cleanup(void);
/* The PS4's floating-point state for guest code on this thread (MXCSR, x87 control word). */
void runtime_set_guest_fpu(void);
/* Guest-visible errno values are FreeBSD's. */
int32_t runtime_guest_errno(int host_errno);
void *runtime_low_map(size_t size, int prot);
void *runtime_image_map(size_t size, int prot);
/* Windows: reserves the PS4 user address range as a placeholder (no-op elsewhere). */
void runtime_memory_reserve(void);
uintptr_t runtime_ajm_resolve(const char *name);
void runtime_ajm_report(void);
uintptr_t runtime_audio_resolve(const char *name);
void runtime_audio_report(void);
uintptr_t runtime_pad_resolve(const char *name);
void runtime_pad_report(void);
int runtime_pad_tool(int test, const char *selected, int strength);
uintptr_t runtime_rtc_resolve(const char *name);
const char *runtime_file_user_dir(void);
void runtime_savedata_configure(const char *title);
uintptr_t runtime_savedata_resolve(const char *name);
/* Trophies (runtime_trophy.c): the folder run.py prepared for the running game (scripts/trophies.py). */
void runtime_trophy_configure(const char *dir);
uintptr_t runtime_trophy_resolve(const char *name);
void runtime_savedata_report(void);
/* Waits up to timeout_ms for a save in progress: 0 none, 1 it finished, -1 timed out. */
int runtime_savedata_wait_idle(unsigned timeout_ms);
int runtime_savedata_pick(int32_t user, const char *title, const char (*names)[32], uint32_t count,
                          int which, const char *focus, char out[32], void *param_out);
void runtime_thread_attach_host(const char *name);
uintptr_t runtime_fiber_resolve(const char *name);
void runtime_fiber_report(void);
/* For fault reports (no allocation, any thread): the guest thread and fiber running here, or NULL. */
const char *runtime_thread_name_here(void);
const char *runtime_fiber_name_here(void);
/* Host functions the loader runs at the start of matching guest functions (probe.c). The guest
 * code is found by `pattern`, not by a fixed address, so every build of a game is covered that
 * contains it: hex bytes separated by spaces, "??" for a byte that differs between builds
 * (RIP-relative displacements, call targets). The pattern must match exactly once in the
 * executable segments; the hook sits `skip` bytes into the match, and `moved` bytes of whole
 * position-independent instructions there move to the thunk. Entries with the same name are
 * variants (one per build of the code, or one per copy of the code in a build): each one that matches is
 * installed, in table order, and a site is hooked once (an entry may be a catch-all after specific ones).
 * The callback gets the guest's rdi, rsi and r14 there, the image base, and the registers the
 * thunk saved. Without a callback, `patch` (`moved` bytes) replaces the code at the hook instead
 * (a fix in the game's code). */
typedef struct {
    uint64_t r15, r13, r12, rbx, r11, r10, r9, r8, rdx, rcx, rax, rflags;
} RuntimeGuestRegs;
typedef struct {
    const char *name;
    const char *pattern;
    size_t skip, moved;
    void (__attribute__((ms_abi)) *callback)(uint64_t rdi, uint64_t rsi, uint64_t image, uint64_t r14,
                                             const RuntimeGuestRegs *regs);
    const unsigned char *patch;
} RuntimeGuestCallback;
const RuntimeGuestCallback *runtime_guest_callbacks(size_t *count);
/* Checkpoint jumps (runtime_checkpoint.c): a task id asked for, run at the game's next frame. */
void runtime_checkpoint_request(uint32_t task);
int runtime_checkpoint_practice(void);
void runtime_checkpoint_set_practice(int on);
int runtime_checkpoint_result(void);
int runtime_checkpoint_available(void);
int runtime_checkpoint_game(void);
#define RUNTIME_CHECKPOINT_FRAME(fn) \
    void __attribute__((ms_abi)) fn(uint64_t rdi, uint64_t rsi, uint64_t image, uint64_t r14, const RuntimeGuestRegs *regs);
RUNTIME_CHECKPOINT_FRAME(runtime_checkpoint_frame_eu)
RUNTIME_CHECKPOINT_FRAME(runtime_checkpoint_frame_us)
RUNTIME_CHECKPOINT_FRAME(runtime_checkpoint_frame_u1_eu)
RUNTIME_CHECKPOINT_FRAME(runtime_checkpoint_frame_u1_us)
RUNTIME_CHECKPOINT_FRAME(runtime_checkpoint_frame_u2_eu)
RUNTIME_CHECKPOINT_FRAME(runtime_checkpoint_frame_u2_us)
#endif
