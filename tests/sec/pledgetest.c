/*
 * pledgetest [dir]: pledge(2) and unveil(2).  Every case runs in a child of
 * its own, since a promise cannot be taken back.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <netdb.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int pass, fail;
static const char *self, *dir = "/tmp";

/* f runs in a child: it must exit 0, or die of SIGABRT when killed is set */
static void
t(const char *what, int killed, void (*f)(void))
{
	pid_t pid;
	int st;

	fflush(stdout);
	if ((pid = fork()) == 0) {
		f();
		_exit(0);
	}
	waitpid(pid, &st, 0);
	if (killed ? WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT : st == 0)
		pass++;
	else {
		fail++;
		printf("FAIL %s: status %#x\n", what, st);
	}
}

static int line;
#define OK(x) do { if (!(x)) { line = __LINE__; \
	printf("  line %d: %s (errno %d)\n", line, #x, errno); \
	fflush(stdout); _exit(1); } } while (0)
#define P(x) OK(pledge(x, NULL) == 0)
#define NO(x, e) OK((x) == -1 && errno == (e))

/* ---- pledge ---- */
static void p_stdio(void)
{
	char b[4]; int p[2]; struct stat sb; void *m; time_t now;
	P("stdio proc"); OK(pipe(p) == 0 && write(p[1], "abc", 3) == 3 && read(p[0], b, 3) == 3);
	OK(fstat(p[0], &sb) == 0); m = malloc(300000); OK(m != NULL); free(m);
	OK(getpid() > 1); now = time(NULL); OK(localtime(&now) != NULL);
	OK(daemon(1, 0) == 0);	/* opens /dev/null: libc may */
}
static void p_open(void) { P("stdio"); open("/etc/rc", O_RDONLY); }
static void p_rpath(void) { P("stdio rpath"); OK(open("/etc/rc", O_RDONLY) >= 0); }
static void p_write(void) { P("stdio rpath"); open("pt.w", O_WRONLY); }
static void p_creat(void) { P("stdio rpath wpath"); open("pt.new", O_WRONLY | O_CREAT, 0600); }
static void p_cpath(void)
{
	int fd; P("stdio rpath wpath cpath");
	OK((fd = open("pt.new", O_RDWR | O_CREAT, 0600)) >= 0); close(fd);
	OK(rename("pt.new", "pt.new2") == 0 && unlink("pt.new2") == 0);
	OK(mkdir("pt.d", 0700) == 0 && rmdir("pt.d") == 0);
}
static void p_chmod(void) { P("stdio rpath wpath cpath"); chmod("pt.w", 0600); }
static void p_fattr(void) { P("stdio rpath fattr"); OK(chmod("pt.w", 0600) == 0); }
static void p_chown(void) { P("stdio rpath fattr"); NO(chown("pt.w", 1, 1), EPERM); OK(chown("pt.w", getuid(), -1) == 0); }
static void p_chown2(void) { P("stdio rpath chown"); OK(chown("pt.w", 1, 1) == 0); OK(chown("pt.w", 0, 0) == 0); }
static void p_sock(void) { P("stdio rpath unix"); socket(AF_INET, SOCK_STREAM, 0); }
static void p_inet(void)
{
	int s, one = 1; P("stdio inet"); OK((s = socket(AF_INET, SOCK_STREAM, 0)) >= 0);
	OK(setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
}
static void p_unix(void) { P("stdio inet"); socket(AF_UNIX, SOCK_STREAM, 0); }
static void p_fork(void) { P("stdio"); fork(); }
static void p_proc(void) { int st; P("stdio proc"); pid_t c = fork(); if (c == 0) _exit(3); OK(waitpid(c, &st, 0) == c && WEXITSTATUS(st) == 3); }
static void p_kill(void) { P("stdio"); OK(kill(getpid(), 0) == 0); kill(getppid(), 0); }
static void p_execno(void) { P("stdio rpath proc"); execl(self, self, "true", (char *)NULL); OK(!"exec"); }
static void p_exec(void) { P("stdio exec"); execl(self, self, "free", (char *)NULL); OK(!"exec"); }
static void p_execp(void) { OK(pledge("stdio exec", "stdio rpath") == 0); execl(self, self, "bound", (char *)NULL); OK(!"exec"); }
static void p_execp2(void) { OK(pledge("stdio exec", "stdio") == 0); execl(self, self, "bound", (char *)NULL); OK(!"exec"); }
static void p_suid(void) { P("stdio"); setuid(1); }
static void p_mount(void) { P("stdio rpath wpath cpath dpath proc exec id"); chroot("/"); }
static void p_more(void) { P("stdio rpath"); NO(pledge("stdio rpath inet", NULL), EPERM); P("stdio"); NO(pledge("stdio rpath", NULL), EPERM); P(""); }
static void p_none(void) { P(""); _exit(0); }
static void p_none2(void) { P(""); getpid(); getuid(); }
static void p_bad(void) { NO(pledge("stdio nonsense", NULL), EINVAL); OK(open("/etc/rc", O_RDONLY) >= 0); }
static void p_error(void)
{
	P("stdio error"); NO(open("/etc/rc", O_RDONLY), ENOSYS); NO(socket(AF_INET, SOCK_STREAM, 0), ENOSYS);
	OK(pledge("stdio rpath error", NULL) == 0); NO(open("/etc/rc", O_RDONLY), ENOSYS);
}
static void onabrt(int s) { (void)s; _exit(0); }
static void p_catch(void)
{
	sigset_t all; signal(SIGABRT, onabrt); sigfillset(&all); sigprocmask(SIG_BLOCK, &all, NULL);
	P("stdio"); open("/etc/rc", O_RDONLY); _exit(0);
}
static void p_getpw(void)
{
	P("stdio getpw"); struct passwd *pw = getpwnam("root"); OK(pw != NULL && pw->pw_uid == 0);
	OK(getgrgid(0) != NULL); open("/etc/group", O_RDONLY);
}
static void p_dns(void) { P("stdio dns"); struct servent *s = getservbyname("ssh", "tcp"); OK(s != NULL && ntohs(s->s_port) == 22); }
static void p_sysctl(void)
{
	int mib[2] = { CTL_HW, HW_NCPUONLINE }, n; size_t l = sizeof(n); char h[256];
	P("stdio"); OK(sysctl(mib, 2, &n, &l, NULL, 0) == 0 && gethostname(h, sizeof(h)) == 0);
}
static void p_sysctl2(void) { int mib[2] = { CTL_KERN, KERN_MAXFILES }, n; size_t l = sizeof(n); P("stdio"); sysctl(mib, 2, &n, &l, NULL, 0); }
static void p_tty(void) { struct termios t0; P("stdio"); OK(isatty(0) || 1); struct winsize w = { 0 }; ioctl(0, TIOCSWINSZ, &w); tcsetattr(0, TCSANOW, &t0); }
static void p_time(void) { struct timeval tv = { 1, 0 }; P("stdio"); NO(adjtime(&tv, NULL), EPERM); OK(adjtime(NULL, &tv) == 0); }
static void p_wxmap(void) { P("stdio"); mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_ANON | MAP_PRIVATE, -1, 0); }
static void p_mkfifo(void) { P("stdio rpath wpath cpath"); mkfifo("pt.fifo", 0600); }
static void p_mkfifo2(void) { P("stdio rpath cpath dpath"); OK(mkfifo("pt.fifo", 0600) == 0 && unlink("pt.fifo") == 0); }
static void p_sendfd(void)
{
	int sv[2], fd = open("/etc/rc", O_RDONLY); char c = 0, cb[CMSG_SPACE(sizeof(int))] = { 0 };
	struct iovec io = { &c, 1 }; struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof(cb) };
	struct cmsghdr *h = CMSG_FIRSTHDR(&m); h->cmsg_len = CMSG_LEN(sizeof(int)); h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS;
	memcpy(CMSG_DATA(h), &fd, sizeof(fd)); OK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	OK(sendmsg(sv[0], &m, 0) == 1); P("stdio"); sendmsg(sv[0], &m, 0);
}
#ifndef NOTHREADS	/* libpthread is static only */
static void *thr(void *a) { (void)a; for (;;) pause(); return NULL; }
static void *thr2(void *a) { (void)a; open("/etc/rc", O_RDONLY); return NULL; }
static void p_thread(void) { pthread_t a, b; pthread_create(&a, NULL, thr, NULL); P("stdio"); pthread_create(&b, NULL, thr2, NULL); pthread_join(b, NULL); }
#endif

/* ---- unveil: u/ has a/ with f, g and s -> f, b/ with h, l -> ../b ---- */
#define R(p) (close(open(p, O_RDONLY)))
static void u_basic(void)
{
	OK(unveil("u/a", "r") == 0); OK(R("u/a/f") == 0 && R("u/a/g") == 0);
	NO(open("u/b/h", O_RDONLY), ENOENT); NO(open("/etc/rc", O_RDONLY), ENOENT);
	NO(open("u/a/f", O_WRONLY), EACCES); NO(open("u/a/n", O_WRONLY | O_CREAT, 0600), EACCES);
	NO(unlink("u/a/f"), EACCES); struct stat sb; NO(stat("u", &sb), ENOENT); OK(stat("u/a", &sb) == 0);
	OK(chdir("u/a") == 0 && R("f") == 0 && R("./g") == 0 && R("../a/f") == 0);
	NO(open("../b/h", O_RDONLY), ENOENT); NO(chdir(".."), ENOENT); NO(chdir("/"), ENOENT);
}
static void u_file(void)
{
	OK(unveil("u/a/f", "rw") == 0 && unveil("u/a/new", "rwc") == 0 && unveil(NULL, NULL) == 0);
	OK(R("u/a/f") == 0); OK(close(open("u/a/f", O_RDWR)) == 0); NO(open("u/a/g", O_RDONLY), ENOENT);
	int fd = open("u/a/new", O_RDWR | O_CREAT, 0600); OK(fd >= 0); OK(unlink("u/a/new") == 0);
	NO(open("u/a/new2", O_RDWR | O_CREAT, 0600), ENOENT); NO(unlink("u/a/f"), EACCES);
	NO(unveil("/", "r"), EPERM); NO(opendir("u/a") ? 0 : -1, ENOENT);
}
static void u_links(void)
{
	OK(unveil("u/a", "r") == 0); OK(R("u/a/s") == 0); NO(open("u/a/l/h", O_RDONLY), ENOENT);
	NO(open("u/a/s2", O_RDONLY), ENOENT);
}
static void u_nested(void)
{
	OK(unveil("u", "r") == 0 && unveil("u/a", "rwc") == 0 && unveil("u/b", "") == 0);
	OK(R("u/top") == 0); NO(open("u/top", O_RDWR), EACCES); OK(close(open("u/a/f", O_RDWR)) == 0);
	NO(open("u/b/h", O_RDONLY), ENOENT); OK(unveil("u/a", "r") == 0); NO(open("u/a/f", O_RDWR), EACCES);
}
static void u_root(void) { OK(unveil("/", "r") == 0); OK(R("/etc/rc") == 0 && R("u/a/f") == 0 && R("/") == 0); NO(open("u/a/f", O_RDWR), EACCES); }
static void u_rename(void)
{
	OK(unveil("u/a", "rwc") == 0); OK(rename("u/a/g", "u/a/g2") == 0 && rename("u/a/g2", "u/a/g") == 0);
	NO(rename("u/a/g", "u/b/g"), ENOENT); NO(link("u/b/h", "u/a/h"), ENOENT); NO(rename("u/b/h", "u/a/h"), ENOENT);
}
static void u_fork(void) { int st; OK(unveil("u/a", "r") == 0); pid_t c = fork(); if (c == 0) { NO(open("u/b/h", O_RDONLY), ENOENT); OK(R("u/a/f") == 0); _exit(0); } OK(waitpid(c, &st, 0) == c && st == 0); }
static void u_exec(void) { OK(unveil("u/a", "r") == 0); NO(execl(self, self, "free", (char *)NULL), ENOENT); OK(unveil(self, "x") == 0); execl(self, self, "free", (char *)NULL); OK(!"exec"); }
static void u_execp(void) { OK(unveil("/", "x") == 0 && pledge("stdio exec", "stdio rpath") == 0); execl(self, self, "seen", (char *)NULL); OK(!"exec"); }
static void u_fd(void) { int d = open("u/b", O_RDONLY); OK(d >= 0 && unveil("u/a", "r") == 0); NO(openat(d, "h", O_RDONLY), ENOENT); NO(openat(d, "../b/h", O_RDONLY), ENOENT); OK(close(openat(d, "../a/f", O_RDONLY)) == 0); OK(fchdir(d) == 0); NO(open("h", O_RDONLY), ENOENT); }
static void u_sock(void)
{
	struct sockaddr_un su = { .sun_family = AF_UNIX }; int s = socket(AF_UNIX, SOCK_STREAM, 0);
	OK(unveil("u/a", "rw") == 0); strlcpy(su.sun_path, "u/a/sock", sizeof(su.sun_path)); NO(bind(s, (void *)&su, sizeof(su)), EACCES);
	OK(unveil("u/a", "rwc") == 0 && bind(s, (void *)&su, sizeof(su)) == 0 && unlink("u/a/sock") == 0);
}
static void u_bad(void) { NO(unveil("u/a", "rq"), EINVAL); NO(unveil("u/none/f", "r"), ENOENT); OK(R("u/b/h") == 0); }
static void u_plno(void) { P("stdio rpath"); unveil("u/a", "r"); }
static void u_plyes(void) { P("stdio rpath unveil"); OK(unveil("u/a", "r") == 0); P("stdio rpath"); OK(R("u/a/f") == 0); NO(open("u/b/h", O_RDONLY), ENOENT); }
static void u_libc(void) { OK(unveil("u/a", "r") == 0); P("stdio rpath getpw"); OK(getpwnam("root") != NULL); time_t n = time(NULL); OK(localtime(&n) != NULL); }
#ifndef NOTHREADS
static void *busy(void *a) { int i; for (i = 0; i < 3000; i++) { R("u/a/f"); R("u/b/h"); } return a; }
static void u_threads(void)
{
	pthread_t th[3]; char n[32]; for (int i = 0; i < 3; i++) pthread_create(&th[i], NULL, busy, NULL);
	for (int i = 0; i < 300; i++) { snprintf(n, sizeof(n), "u/a/x%d", i % 200); OK(unveil(n, "r") == 0); }
	P("stdio"); for (int i = 0; i < 3; i++) pthread_join(th[i], NULL);
}
#endif
static void u_max(void) { char n[32]; int i, r = 0; for (i = 0; i < 2000 && r == 0; i++) { snprintf(n, sizeof(n), "u/a/y%d", i); r = unveil(n, "r"); } OK(r == -1 && errno == E2BIG && i > 100); }

int
main(int argc, char **argv)
{
	self = strchr(argv[0], '/') ? argv[0] : "/usr/bin/pledgetest";
	if (argc > 1 && !strcmp(argv[1], "free"))	/* no promises left */
		return socket(AF_INET, SOCK_STREAM, 0) < 0 || open("/etc/rc", O_RDONLY) < 0;
	if (argc > 1 && !strcmp(argv[1], "bound")) {
		OK(open("/etc/rc", O_RDONLY) >= 0);
		return fork() >= 0;	/* must not get here */
	}
	if (argc > 1 && !strcmp(argv[1], "seen")) { NO(open("/etc/rc", O_RDONLY), EACCES); return 0; }
	if (argc > 1)
		dir = argv[1];
	if (chdir(dir) || system("rm -rf u pt.*; mkdir -p u/a u/b && echo f >u/a/f && echo g >u/a/g && echo h >u/b/h && echo t >u/top && "
	    "ln -s f u/a/s && ln -s ../b/h u/a/s2 && ln -s ../b u/a/l && echo w >pt.w"))
		errx(1, "set up");
	t("stdio", 0, p_stdio); t("open", 1, p_open); t("rpath", 0, p_rpath); t("write", 1, p_write);
	t("create", 1, p_creat); t("cpath", 0, p_cpath); t("chmod", 1, p_chmod); t("fattr", 0, p_fattr);
	if (getuid() == 0) { t("chown", 0, p_chown); t("chown any", 0, p_chown2); t("adjtime", 0, p_time); }
	t("inet socket", 1, p_sock); t("inet", 0, p_inet); t("unix socket", 1, p_unix); t("fork", 1, p_fork);
	t("proc", 0, p_proc); t("kill", 1, p_kill); t("no exec", 1, p_execno); t("exec", 0, p_exec);
	t("execpromises", 1, p_execp); t("execpromises open", 1, p_execp2); t("setuid", 1, p_suid); t("chroot", 1, p_mount);
	t("only less", 0, p_more); t("empty", 0, p_none); t("empty, more", 1, p_none2); t("unknown", 0, p_bad);
	t("error", 0, p_error); t("SIGABRT caught", 1, p_catch); t("getpw", 1, p_getpw); t("dns", 0, p_dns);
	t("sysctl", 0, p_sysctl); t("sysctl other", 1, p_sysctl2); t("tty", 1, p_tty); t("exec map", 1, p_wxmap);
	t("mkfifo", 1, p_mkfifo); t("dpath", 0, p_mkfifo2); t("sendfd", 1, p_sendfd);
#ifndef NOTHREADS
	t("thread", 1, p_thread); t("unveil threads", 1, u_threads);
#endif
	t("unveil", 0, u_basic); t("unveil files", 0, u_file); t("unveil links", 0, u_links); t("unveil nested", 0, u_nested);
	t("unveil /", 0, u_root); t("unveil rename", 0, u_rename); t("unveil fork", 0, u_fork); t("unveil exec", 0, u_exec);
	t("unveil, execpromises", 0, u_execp); t("unveil *at", 0, u_fd); t("unveil socket", 0, u_sock); t("unveil errors", 0, u_bad);
	t("unveil unpledged", 1, u_plno); t("unveil pledged", 0, u_plyes); t("unveil libc", 0, u_libc);
	t("unveil many", 0, u_max);
	system("rm -rf u pt.*");
	printf("pledgetest: %d passed, %d failed\n", pass, fail);
	return fail != 0;
}
