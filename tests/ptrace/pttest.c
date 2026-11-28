/*
 * pttest: ptrace(2) on unoq.  One "PASS name" / "FAIL name: why" line per
 * check and a final "pttest: N passed, M failed".
 */
#include <sys/types.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <machine/reg.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int npass, nfail;

#define CHECK(name, cond, ...) do {					\
	if (cond) { npass++; printf("PASS %s\n", name); }		\
	else { nfail++; printf("FAIL %s: ", name); printf(__VA_ARGS__);	\
	    printf(" (errno %d)\n", errno); }				\
} while (0)

static int
stopped_with(pid_t pid, int sig)
{
	int st;
	if (waitpid(pid, &st, 0) != pid)
		return 0;
	return WIFSTOPPED(st) && WSTOPSIG(st) == sig;
}

static int
exit_code(pid_t pid)
{
	int st;
	if (waitpid(pid, &st, 0) != pid)
		return -1000;
	if (WIFEXITED(st))
		return WEXITSTATUS(st);
	if (WIFSIGNALED(st))
		return -WTERMSIG(st);
	return -999;
}

/* exec under trace, registers, reading text, single-step */
static void
t_exec_step(void)
{
	struct reg r;
	pid_t pid = fork();

	if (pid == 0) {
		ptrace(PT_TRACE_ME, 0, NULL, 0);
		execl("/bin/echo", "echo", "traced-echo", (char *)NULL);
		_exit(99);
	}
	CHECK("exec.sigtrap", stopped_with(pid, SIGTRAP), "no SIGTRAP stop");
	CHECK("getregs", ptrace(PT_GETREGS, pid, (caddr_t)&r, 0) == 0 &&
	    r.r_pc != 0, "pc %#llx", (unsigned long long)r.r_pc);
	errno = 0;
	int insn = ptrace(PT_READ_I, pid, (caddr_t)r.r_pc, 0);
	CHECK("read_i", errno == 0 && insn != 0, "insn %#x", insn);

	uint64_t pc0 = r.r_pc;
	int stepped = 0, ok = 1;
	for (int i = 0; i < 5; i++) {
		if (ptrace(PT_STEP, pid, (caddr_t)1, 0) != 0 ||
		    !stopped_with(pid, SIGTRAP)) {
			ok = 0;
			break;
		}
		ptrace(PT_GETREGS, pid, (caddr_t)&r, 0);
		stepped++;
	}
	CHECK("step", ok && stepped == 5 && r.r_pc != pc0,
	    "%d steps, pc %#llx -> %#llx", stepped,
	    (unsigned long long)pc0, (unsigned long long)r.r_pc);

	struct fpreg f;
	CHECK("getfpregs", ptrace(PT_GETFPREGS, pid, (caddr_t)&f, 0) == 0,
	    "failed");
	CHECK("continue.exit", ptrace(PT_CONTINUE, pid, (caddr_t)1, 0) == 0 &&
	    exit_code(pid) == 0, "child did not exit 0");
}

/* write the child's data, private to it */
static volatile int flag;
static char secret[] = "unoq-ptrace-secret";

static void
t_memory(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		ptrace(PT_TRACE_ME, 0, NULL, 0);
		raise(SIGSTOP);
		_exit(flag);
	}
	CHECK("raise.sigstop", stopped_with(pid, SIGSTOP), "no SIGSTOP stop");
	CHECK("write_d", ptrace(PT_WRITE_D, pid, (caddr_t)&flag, 42) == 0,
	    "failed");
	char buf[32] = { 0 };
	struct ptrace_io_desc io = { PIOD_READ_D, secret, buf, sizeof(secret) };
	CHECK("pt_io.read", ptrace(PT_IO, pid, (caddr_t)&io, 0) == 0 &&
	    io.piod_len == sizeof(secret) && strcmp(buf, secret) == 0,
	    "got '%s' len %zu", buf, io.piod_len);
	CHECK("write_d.private", flag == 0, "our flag changed to %d", flag);
	CHECK("write_d.seen", ptrace(PT_CONTINUE, pid, (caddr_t)1, 0) == 0 &&
	    exit_code(pid) == 42, "child did not exit 42");
}

/* the tracer drops one signal and passes the next */
static volatile int got_usr1;
static void on_usr1(int s) { got_usr1++; }

static void
t_signals(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		signal(SIGUSR1, on_usr1);
		ptrace(PT_TRACE_ME, 0, NULL, 0);
		raise(SIGUSR1);		/* dropped by the tracer */
		raise(SIGUSR1);		/* passed on */
		_exit(got_usr1);
	}
	CHECK("signal.stop1", stopped_with(pid, SIGUSR1), "no stop");
	ptrace(PT_CONTINUE, pid, (caddr_t)1, 0);
	CHECK("signal.stop2", stopped_with(pid, SIGUSR1), "no second stop");
	ptrace(PT_CONTINUE, pid, (caddr_t)1, SIGUSR1);
	int rc = exit_code(pid);
	CHECK("signal.drop+pass", rc == 1, "handler ran %d times", rc);
}

/* attach to a running child, detach again */
static void
t_attach(void)
{
	struct reg r;
	pid_t pid = fork();

	if (pid == 0) {
		for (;;)
			usleep(10000);
	}
	usleep(100000);
	CHECK("attach", ptrace(PT_ATTACH, pid, NULL, 0) == 0, "failed");
	CHECK("attach.stop", stopped_with(pid, SIGSTOP), "no stop");
	CHECK("attach.regs", ptrace(PT_GETREGS, pid, (caddr_t)&r, 0) == 0,
	    "getregs");
	CHECK("detach", ptrace(PT_DETACH, pid, (caddr_t)1, 0) == 0, "failed");
	usleep(100000);
	errno = 0;
	CHECK("detached", ptrace(PT_GETREGS, pid, (caddr_t)&r, 0) == -1 &&
	    errno == ESRCH, "still traced");
	kill(pid, SIGTERM);
	CHECK("detach.runs", exit_code(pid) == -SIGTERM, "did not die by TERM");
	errno = 0;
	CHECK("attach.self", ptrace(PT_ATTACH, getpid(), NULL, 0) == -1,
	    "attached to ourselves");
}

/* a breakpoint written into text stops the child, never us */
__attribute__((noinline)) static int
target(int x)
{
	return x * 3 + 1;
}

static void
t_breakpoint(void)
{
	pid_t pid = fork();
	struct reg r;

	if (pid == 0) {
		ptrace(PT_TRACE_ME, 0, NULL, 0);
		raise(SIGSTOP);
		_exit(target(4));	/* 13 */
	}
	stopped_with(pid, SIGSTOP);
	errno = 0;
	int orig = ptrace(PT_READ_I, pid, (caddr_t)target, 0);
	CHECK("bp.read", errno == 0, "read text");
	CHECK("bp.write", ptrace(PT_WRITE_I, pid, (caddr_t)target,
	    (int)0xd4200000 /* brk #0 */) == 0, "write text");
	ptrace(PT_CONTINUE, pid, (caddr_t)1, 0);
	CHECK("bp.hit", stopped_with(pid, SIGTRAP) &&
	    ptrace(PT_GETREGS, pid, (caddr_t)&r, 0) == 0 &&
	    r.r_pc == (uint64_t)(uintptr_t)target, "pc %#llx want %p",
	    (unsigned long long)r.r_pc, (void *)target);
	CHECK("bp.private", target(4) == 13, "our text was patched");
	ptrace(PT_WRITE_I, pid, (caddr_t)target, orig);
	ptrace(PT_CONTINUE, pid, (caddr_t)1, 0);
	CHECK("bp.restore", exit_code(pid) == 13, "child result wrong");
}

int
main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	t_exec_step();
	t_memory();
	t_signals();
	t_attach();
	t_breakpoint();
	printf("pttest: %d passed, %d failed\n", npass, nfail);
	return nfail != 0;
}
