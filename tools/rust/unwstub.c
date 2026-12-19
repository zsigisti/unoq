/* std's backtrace code links these; with panic=abort nothing unwinds */
int
_Unwind_Backtrace(void *fn, void *arg)
{
	return 5;	/* _URC_END_OF_STACK: no frames */
}

unsigned long
_Unwind_GetIP(void *ctx)
{
	return 0;
}
