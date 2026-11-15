.if !defined(_BSD_OWN_MK_)
_BSD_OWN_MK_=1
COMPILER_VERSION?=	clang
BINOWN?=	root
BINGRP?=	bin
BINMODE?=	555
NONBINMODE?=	444
DIRMODE?=	755
SHAREDIR?=	/usr/share
MANDIR?=	/usr/share/man/man
LIBDIR?=	/usr/lib
BINDIR?=	/usr/bin
ELF_TOOLCHAIN?=	yes
LINKER_VERSION?= lld
NOPROFILE=	yes
NOPIC=		yes
NOMAN=		yes
PICFLAG?=	-fpic
INSTALL?=	install
INSTALL_COPY?=	-c
STATIC?=	-static
DEBUG?=
.endif
