/*
 * opencode-shim.so — patch de runtime para rodar o Bun Android no Termux.
 *
 * O problema: o Android aplica uma política seccomp (zygote) que mata
 * com SIGSYS qualquer processo de app que chame syscalls fora da
 * allowlist — close_range, openat2, fchmodat2, pidfd_open, clone3...
 * O Bun chama essas syscalls esperando ENOSYS para cair no fallback;
 * no Termux ele recebe "Bad system call" e morre (exit 159).
 *
 * A correção (mesma ideia do PR oven-sh/bun#39775, que não foi
 * mergeado): um handler de SIGSYS que reconhece a trap do seccomp,
 * pula a instrução svc e devolve -ENOSYS no registrador de retorno.
 * O Bun então roda o fallback dele como se a syscall não existisse.
 *
 * De quebra, redireciona caminhos que não existem no Android:
 * /bin/sh, /bin/bash, /usr/bin/env -> $PREFIX/bin/...
 * /tmp/... -> $TMPDIR/...  e  /etc/resolv.conf -> $PREFIX/etc/resolv.conf
 *
 * Uso: LD_PRELOAD=$PREFIX/libexec/opencode/opencode-shim.so opencode.bin
 * Compilar: clang -shared -fPIC -O2 -o opencode-shim.so opencode-shim.c -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <unistd.h>

#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif

static struct sigaction app_sigsys; /* handler que o app registrou */
static int have_app_sigsys;

static void sigsys_handler(int signo, siginfo_t *info, void *uc_) {
    if (info && info->si_code == SYS_SECCOMP) {
        ucontext_t *uc = (ucontext_t *)uc_;
#if defined(__aarch64__)
        /* svc é 4 bytes; x0 = retorno da syscall */
        uc->uc_mcontext.pc += 4;
        uc->uc_mcontext.regs[0] = (unsigned long)(-ENOSYS);
#elif defined(__x86_64__)
        uc->uc_mcontext.gregs[REG_RIP] += 2; /* syscall = 0f 05 */
        uc->uc_mcontext.gregs[REG_RAX] = -ENOSYS;
#endif
        return;
    }
    /* SIGSYS de verdade (kill): repassa para quem o app registrou. */
    if (have_app_sigsys && app_sigsys.sa_handler != SIG_DFL &&
        app_sigsys.sa_handler != SIG_IGN) {
        if (app_sigsys.sa_flags & SA_SIGINFO)
            app_sigsys.sa_sigaction(signo, info, uc_);
        else
            app_sigsys.sa_handler(signo);
        return;
    }
    signal(SIGSYS, SIG_DFL);
    syscall(SYS_kill, getpid(), SIGSYS);
}

static void install_sigsys(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sigsys_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    syscall(SYS_rt_sigaction, SIGSYS, &sa, NULL, _NSIG / 8);
}

__attribute__((constructor)) static void shim_init(void) {
    install_sigsys();
    /* Heap tagging do Android põe uma tag no byte alto dos ponteiros
     * do malloc. O OpenTUI guarda handles nativos em Number do JS e
     * recusa ponteiro acima de 2^53 ("Pointer exceeds safe integer
     * range"). Desligar a tag no início do processo faz os handles
     * voltarem como endereços normais. */
#ifdef M_BIONIC_SET_HEAP_TAGGING_LEVEL
    mallopt(M_BIONIC_SET_HEAP_TAGGING_LEVEL, M_HEAP_TAGGING_LEVEL_NONE);
#endif
#ifdef PR_SET_TAGGED_ADDR_CTRL
    prctl(PR_SET_TAGGED_ADDR_CTRL, 0, 0, 0, 0);
#endif
}

/* O app (Bun/JS) pode registrar o próprio SIGSYS; guardamos o dele e
 * mantemos o nosso instalado por cima. */
int sigaction(int signo, const struct sigaction *act, struct sigaction *old) {
    static int (*real)(int, const struct sigaction *, struct sigaction *);
    if (!real)
        real = dlsym(RTLD_NEXT, "sigaction");
    if (signo != SIGSYS)
        return real(signo, act, old);
    if (old) {
        if (have_app_sigsys)
            *old = app_sigsys;
        else {
            memset(old, 0, sizeof(*old));
            old->sa_handler = SIG_DFL;
        }
    }
    if (act) {
        app_sigsys = *act;
        have_app_sigsys = 1;
        install_sigsys();
    }
    return 0;
}

sighandler_t signal(int signo, sighandler_t handler) {
    static sighandler_t (*real)(int, sighandler_t);
    if (!real)
        real = dlsym(RTLD_NEXT, "signal");
    if (signo != SIGSYS)
        return real(signo, handler);
    sighandler_t prev = have_app_sigsys ? app_sigsys.sa_handler : SIG_DFL;
    memset(&app_sigsys, 0, sizeof(app_sigsys));
    app_sigsys.sa_handler = handler;
    have_app_sigsys = 1;
    install_sigsys();
    return prev;
}

/* Trap com SIGSYS bloqueado é fatal: nunca deixa bloquear. */
static void unblock_sigsys(sigset_t *set) {
    if (set)
        sigdelset(set, SIGSYS);
}

int sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    static int (*real)(int, const sigset_t *, sigset_t *);
    if (!real)
        real = dlsym(RTLD_NEXT, "sigprocmask");
    if (set && how != SIG_UNBLOCK) {
        sigset_t copy = *set;
        unblock_sigsys(&copy);
        return real(how, &copy, old);
    }
    return real(how, set, old);
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *old) {
    static int (*real)(int, const sigset_t *, sigset_t *);
    if (!real)
        real = dlsym(RTLD_NEXT, "pthread_sigmask");
    if (set && how != SIG_UNBLOCK) {
        sigset_t copy = *set;
        unblock_sigsys(&copy);
        return real(how, &copy, old);
    }
    return real(how, set, old);
}

/* ---- caminhos que não existem no Android ---- */

static const char *prefix(void) {
    const char *p = getenv("PREFIX");
    return p && *p ? p : "/data/data/com.termux/files/usr";
}

/* Devolve caminho redirecionado em buf, ou NULL se não precisa. */
static const char *redirect(const char *path, char *buf, size_t size) {
    if (!path)
        return NULL;
    const char *base = NULL;
    if (strcmp(path, "/bin/sh") == 0)
        base = "/bin/sh";
    else if (strcmp(path, "/bin/bash") == 0)
        base = "/bin/bash";
    else if (strcmp(path, "/usr/bin/env") == 0)
        base = "/bin/env";
    else if (strcmp(path, "/etc/resolv.conf") == 0)
        base = "/etc/resolv.conf";
    if (base) {
        if (snprintf(buf, size, "%s%s", prefix(), base) < (int)size)
            return buf;
        return NULL;
    }
    if (strncmp(path, "/tmp/", 5) == 0 || strcmp(path, "/tmp") == 0) {
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !*tmp)
            tmp = "/data/data/com.termux/files/usr/tmp";
        if (snprintf(buf, size, "%s%s", tmp, path + 4) < (int)size)
            return buf;
    }
    return NULL;
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    static int (*real)(const char *, char *const[], char *const[]);
    if (!real)
        real = dlsym(RTLD_NEXT, "execve");
    char buf[1024];
    const char *p = redirect(path, buf, sizeof(buf));
    return real(p ? p : path, argv, envp);
}

int open(const char *path, int flags, ...) {
    static int (*real)(const char *, int, ...);
    if (!real)
        real = dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    char buf[1024];
    const char *p = redirect(path, buf, sizeof(buf));
    return real(p ? p : path, flags, mode);
}

int openat(int dirfd, const char *path, int flags, ...) {
    static int (*real)(int, const char *, int, ...);
    if (!real)
        real = dlsym(RTLD_NEXT, "openat");
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    char buf[1024];
    const char *p = dirfd == AT_FDCWD ? redirect(path, buf, sizeof(buf)) : NULL;
    return real(dirfd, p ? p : path, flags, mode);
}

/* ---- syscalls novas demais para kernels antigos (ex.: tablet 4.19) ----
 * Bun chama epoll_pwait2 (kernel 5.11+), close_range (5.9+), openat2
 * (5.6+), faccessat2 (5.8+), pidfd_open (5.3+) esperando fallback em
 * ENOSYS, mas em kernel velho + seccomp isso pode virar segfault
 * (0x10000004 no tablet do Ryan). Interceptamos na libc e damos o
 * fallback seguro direto, sem chegar na syscall nova. */
#include <sys/epoll.h>
#include <time.h>
#include <limits.h>

int epoll_pwait2(int epfd, struct epoll_event *events, int maxevents,
                 const struct timespec *timeout, const sigset_t *sigmask) {
    int ms = -1;
    if (timeout) {
        long long total = (long long)timeout->tv_sec * 1000 +
                          timeout->tv_nsec / 1000000;
        if (timeout->tv_nsec % 1000000) total++;
        ms = total > INT_MAX ? INT_MAX : (int)total;
    }
    return epoll_pwait(epfd, events, maxevents, ms, sigmask);
}

int close_range(unsigned int first, unsigned int last, int flags) {
    /* Emula fechando um a um (ignora CLOSE_RANGE_CLOEXEC: fecha mesmo). */
    (void)flags;
    if (last > 65536) last = 65536;
    for (unsigned int fd = first; fd <= last; fd++)
        close((int)fd);
    return 0;
}

int openat2(int dirfd, const char *path, void *how, size_t size) {
    (void)dirfd; (void)path; (void)how; (void)size;
    errno = ENOSYS;
    return -1;
}

int faccessat2(int dirfd, const char *path, int mode, int flags) {
    return faccessat(dirfd, path, mode, flags);
}

int pidfd_open(pid_t pid, unsigned int flags) {
    (void)pid; (void)flags;
    errno = ENOSYS;
    return -1;
}

int clone3(void *args, size_t size) {
    (void)args; (void)size;
    errno = ENOSYS;
    return -1;
}

/* ---- syscall() cru: Bun chama io_uring/epoll_pwait2 direto ----
 * As interceptações de wrapper acima não pegam quando o Bun usa
 * syscall(NR_...) direto. Em kernel 4.19 (tablet) isso crasha em
 * vez de cair no fallback. Aqui devolvemos ENOSYS limpo para as
 * syscalls pós-4.19 e repassamos o resto via asm, sem recursão
 * no dlsym. Números asm-generic, iguais em aarch64 e x86_64. */
static long raw_syscall6(long nr, long a1, long a2, long a3,
                         long a4, long a5, long a6) {
#if defined(__aarch64__)
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    register long x3 __asm__("x3") = a4;
    register long x4 __asm__("x4") = a5;
    register long x5 __asm__("x5") = a6;
    __asm__ volatile("svc 0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
#elif defined(__x86_64__)
    long ret;
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(nr), "D"(a1), "S"(a2), "d"(a3),
                       "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
#else
    (void)nr; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return -ENOSYS;
#endif
}

static int blocked_syscall(long nr) {
    switch (nr) {
    case 425: /* io_uring_setup */
    case 426: /* io_uring_enter */
    case 427: /* io_uring_register */
    case 434: /* pidfd_open */
    case 435: /* clone3 */
    case 436: /* close_range */
    case 437: /* openat2 */
    case 438: /* pidfd_getfd */
    case 439: /* faccessat2 */
    case 440: /* process_madvise */
    case 441: /* epoll_pwait2 */
    case 442: /* mount_setattr */
    case 452: /* fchmodat2 */
        return 1;
    default:
        return 0;
    }
}

long syscall(long nr, ...) {
    va_list ap;
    va_start(ap, nr);
    long a1 = va_arg(ap, long);
    long a2 = va_arg(ap, long);
    long a3 = va_arg(ap, long);
    long a4 = va_arg(ap, long);
    long a5 = va_arg(ap, long);
    long a6 = va_arg(ap, long);
    va_end(ap);
    if (blocked_syscall(nr)) {
        errno = ENOSYS;
        return -1;
    }
    long ret = raw_syscall6(nr, a1, a2, a3, a4, a5, a6);
    if (ret < 0 && ret >= -4095) {
        errno = (int)-ret;
        return -1;
    }
    return ret;
}

int io_uring_setup(unsigned int entries, void *params) {
    (void)entries; (void)params;
    errno = ENOSYS;
    return -1;
}

int io_uring_enter(int fd, unsigned int to_submit, unsigned int min_complete,
                   unsigned int flags, void *sig, size_t sigsz) {
    (void)fd; (void)to_submit; (void)min_complete;
    (void)flags; (void)sig; (void)sigsz;
    errno = ENOSYS;
    return -1;
}

int io_uring_register(int fd, unsigned int opcode, void *arg,
                      unsigned int nr_args) {
    (void)fd; (void)opcode; (void)arg; (void)nr_args;
    errno = ENOSYS;
    return -1;
}
