# profile: the full development system every other profile builds on
#
# Kernel options for this profile.  Other profiles start with
#   include profiles/base/kernel.mk
# and add to it:
#   KOPTIONS    += wg pf          optional kernel parts (KOPT_ALL in Makefile)
#   KSRCS_DROP  += sys/dev/...    sources left out of the kernel
#   KCFLAGS_PROFILE += -D...      extra kernel defines
KOPTIONS	+= wlan
