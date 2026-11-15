.include <bsd.own.mk>
.if defined(PROG) && !defined(SRCS)
SRCS=	${PROG}.c
.endif
.include <bsd.dump.mk>
