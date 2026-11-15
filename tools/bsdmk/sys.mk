# Shim: evaluate OpenBSD Makefiles only to extract variables.
MACHINE?=	arm64
MACHINE_ARCH?=	aarch64
MACHINE_CPU?=	aarch64
.SUFFIXES: .c .S .s .o .y .l .cc .cpp
CC?=		clang
CFLAGS?=	-O2 -pipe
