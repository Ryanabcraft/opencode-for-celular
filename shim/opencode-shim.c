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
