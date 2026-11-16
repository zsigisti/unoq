/*
 * init(8) for unoq: minimal and BSD-mannered.
 *
 * Runs /etc/rc, then keeps a login shell on the console: new session,
 * console as controlling terminal, respawn on exit.  Reaps orphans.
 * SIGTERM -> shell gets SIGHUP; SIGUSR1 -> halt; SIGINT -> reboot.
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

static void
onsig(int sig)
{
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

static void
run_rc(void)
{
	pid_t pid;
	int st;

	if (access("/etc/rc", R_OK) != 0)
		return;
	if ((pid = fork()) == 0) {
		setsid();
		execl("/bin/ksh", "sh", "/etc/rc", (char *)NULL);
		_exit(127);
	}
	while (waitpid(pid, &st, 0) == -1)
		;
}

static pid_t
spawn_shell(void)
{
	pid_t pid = fork();

	if (pid != 0)
		return pid;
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
	int st;

	if (getpid() != 1)
		errx(1, "must run as process 1");
	console_stdio();
	signal(SIGTERM, onsig);
	signal(SIGINT, onsig);
	signal(SIGUSR1, onsig);
	signal(SIGTSTP, SIG_IGN);
	signal(SIGTTIN, SIG_IGN);
	signal(SIGTTOU, SIG_IGN);
	signal(SIGHUP, SIG_IGN);	/* reboot(8) "restarts" init with it */

	run_rc();
	shell = spawn_shell();
	for (;;) {
		pid = wait(&st);
		if (want == SIGUSR1 || want == SIGINT) {
			kill(-1, SIGTERM);
			sleep(1);
			sync();
			reboot(want == SIGUSR1 ? RB_HALT | RB_POWERDOWN :
			    RB_AUTOBOOT);
		}
		if (pid == shell || pid == -1) {
			if (pid == shell)
				sleep(1);	/* don't spin on a broken shell */
			shell = spawn_shell();
		}
	}
}
