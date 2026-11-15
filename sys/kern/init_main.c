/* Machine-independent startup. */
#include <sys/systm.h>
#include <machine/cpufunc.h>

void
main(void)
{
	printf("main: interrupts on\n");
	intr_enable();
	uint64_t t0 = ticks;
	while (ticks < t0 + 100)
		wfi();
	printf("main: 1 second of ticks seen (%llu)\n", ticks);
	panic("nothing more to do yet");
}
