PACKAGE=lib${LIB}
LIB=	vmmapi
SHLIB_MAJOR=	7
SRCS=	vmmapi.c
INCS=	vmmapi.h

CFLAGS+= -I${SRCTOP}/include -I${SRCTOP}/sys -I${.CURDIR}

.PATH:	${.CURDIR}/${MACHINE_CPUARCH}

.include "${MACHINE_CPUARCH}/Makefile.inc"

LIBADD=	util

.include <bsd.lib.mk>
