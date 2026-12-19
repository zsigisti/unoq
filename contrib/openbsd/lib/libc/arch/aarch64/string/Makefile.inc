# $OpenBSD: Makefile.inc,v 1.2 2020/06/26 20:16:21 naddy Exp $
# unoq: memcpy/memmove/bcopy, memset/bzero, memcmp/bcmp, memchr, strlen,
# strcmp, strncmp, strchr, strrchr come from Arm Optimized Routines (aor/),
# given libc's names by the *-aor.S wrappers.

SRCS+=	memcpy-aor.S memset-aor.S memcmp-aor.S memchr-aor.S \
	strlen-aor.S strcmp-aor.S strncmp-aor.S strchr-aor.S strrchr-aor.S \
	ffs.S \
	strcat.c strcpy.c strcspn.c strlcat.c strlcpy.c \
	strncat.c  strncpy.c strpbrk.c strsep.c \
	strspn.c swab.c strstr.c
