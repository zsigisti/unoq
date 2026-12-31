# Userland of the base profile, sourced by tools/build-userland.sh.
# A profile that builds on base sources this file and edits the lists:
#   . profiles/base/userland.sh
#   SBIN="$SBIN pfctl"; UBIN=$(drop "$UBIN" tmux mg)
# BIN/SBIN/USBIN/UBIN are OpenBSD programs from contrib/openbsd, installed into
# /bin, /sbin, /usr/sbin and /usr/bin.  EXTRAS names the extra_* steps
# in build-userland.sh (or in the profile's own userland.sh) to run.

BIN="cat chmod cp date dd df echo expr hostname kill ln ls md5 mkdir mv pax ps pwd
    rm rmdir sleep stty sync test"
SBIN="dmesg reboot mount umount disklabel fdisk newfs fsck fsck_ffs mount_ffs dumpfs
    mknod ping ifconfig route dhcpleased resolvd slaacd sysctl"
USBIN="pwd_mkdb arp dhcpleasectl tcpdump gpioctl"
UBIN="login su w mg top tput basename cmp compress cut diff dirname du env false find grep head hexdump id
    nice printf readlink sed seq sort stat tail tee time touch tr true
    uname uniq uudecode uuencode wc which xargs yes
    ipcs ipcrm script tmux netstat nc vmstat awk pkill"
EXTRAS="less vi hassh64 emmcctl fstrim btd play audiotest pledgetest modemd ntpd syslogd cron ssh kmemstat waitstat mtools locale thrtest ipctests nettests kqtest devkqtest ktrace pttest polltest malloctest dynlink pkg swaptest glocktest flocktest fcntltest nameracetest churntest storetest fsynctest parreadtest rwmix forktest thrmemtest hugetest reaptest sigiotest memtest rawtest linux leaksoak schedtest preempttest intrload regtest strtest smpstress filemaptest sharemaptest tmpfstest abitest clocktest idletest"
