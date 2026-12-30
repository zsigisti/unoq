/*
 * init(8) for unoq: minimal and BSD-mannered.
 *
 * Runs /etc/rc, then keeps a login shell on the console: new session,
 * console as controlling terminal, respawn on exit.  Reaps orphans.
 * SIGUSR1 -> halt; SIGINT -> reboot; both run "rc shutdown" first.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t want;
static sigset_t nosigs;

static void
onsig(int sig)
{
	if (sig == SIGINT || sig == SIGUSR1)
		want = sig;
}

static void
console_stdio(void)
{
	int fd = open("/dev/console", O_RDWR | O_NOCTTY);

	if (fd < 0)
		return;
	dup2(fd, 0);
	dup2(fd, 1);
	dup2(fd, 2);
	if (fd > 2)
		close(fd);
}

/* /etc/rc, or "/etc/rc shutdown"; gives up on it after secs (0: never) */
static void
run_rc(const char *arg, int secs)
{
	pid_t pid;
	int st;

	if (access("/etc/rc", R_OK) != 0)
		return;
	if ((pid = fork()) == 0) {
		setsid();
		sigprocmask(SIG_SETMASK, &nosigs, NULL);
		execl("/bin/ksh", "sh", "/etc/rc", arg, (char *)NULL);
		_exit(127);
	}
	if (pid == -1)
		return;
	for (int n = 0; waitpid(pid, &st, secs ? WNOHANG : 0) != pid; n++) {
		if (secs == 0)
			continue;
		if (n >= secs * 10)
			return;
		usleep(100000);
	}
}

static void
shutdown_now(int how)
{
	run_rc("shutdown", 30);
	kill(-1, SIGTERM);
	sleep(1);
	sync();
	reboot(how);
}

static pid_t
spawn_shell(void)
{
	pid_t pid = fork();

	if (pid != 0)
		return pid;
	sigprocmask(SIG_SETMASK, &nosigs, NULL);
	setsid();
	console_stdio();
	ioctl(0, TIOCSCTTY, 0);
	tcsetpgrp(0, getpid());
	signal(SIGTERM, SIG_DFL);
	signal(SIGINT, SIG_DFL);
	signal(SIGUSR1, SIG_DFL);
	setenv("HOME", "/root", 0);
	setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 0);
	setenv("TERM", "vt220", 0);
	setenv("USER", "root", 0);
	setenv("SHELL", "/bin/ksh", 0);
	chdir("/root");
	execl("/bin/ksh", "-ksh", (char *)NULL);
	_exit(127);
}

int
main(int argc, char *argv[])
{
	pid_t shell, pid;
	sigset_t block;
	int st;

	if (getpid() != 1)
		errx(1, "must run as process 1");
	console_stdio();
	/* blocked except in sigsuspend(), so that none can slip in between the
	 * look at "want" and the wait */
	sigemptyset(&nosigs);
	sigemptyset(&block);
	sigaddset(&block, SIGINT);
	sigaddset(&block, SIGUSR1);
	sigaddset(&block, SIGCHLD);
	sigprocmask(SIG_BLOCK, &block, NULL);
	signal(SIGTERM, onsig);		/* not SIG_IGN: rc would inherit it */
	signal(SIGINT, onsig);
	signal(SIGUSR1, onsig);
	signal(SIGCHLD, onsig);
	signal(SIGTSTP, SIG_IGN);
	signal(SIGTTIN, SIG_IGN);
	signal(SIGTTOU, SIG_IGN);
	signal(SIGHUP, SIG_IGN);	/* reboot(8) "restarts" init with it */

	run_rc(NULL, 0);
	shell = spawn_shell();
	for (;;) {
		while ((pid = waitpid(-1, &st, WNOHANG)) > 0)
			if (pid == shell)
				shell = -1;
		if (want == SIGUSR1 || want == SIGINT)
			shutdown_now(want == SIGUSR1 ?
			    RB_HALT | RB_POWERDOWN : RB_AUTOBOOT);
		if (shell == -1) {
			sleep(1);	/* don't spin on a broken shell */
			shell = spawn_shell();
			continue;
		}
		sigsuspend(&nosigs);
	}
}
