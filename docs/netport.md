# Plan: porting OpenBSD's network stack (IPv4, ARP, ICMP, UDP, TCP, routing) into unoq

I checked your claims against the code and they all hold. unoq has no sockets, mbufs, pool(9), timeout(9), task(9), softintr or kqueue. I found two pre-existing problems that the port depends on, covered in section 5:
- **Lost wakeup in `tsleep`.** Socket sleeps with no timeout can hang forever.
- **`DTYPE_PIPE` has the wrong value.** It must be renumbered before sockets exist.

The source tree is OpenBSD 8.0-current (2026). One fact shapes the whole port: current OpenBSD sockets no longer have a poll operation, only a kqueue filter (`fo_kqfilter`). unoq's poll calls the file's `fo_poll`, so you have to write a socket poll function yourself.

## 1. OpenBSD source files

The `wc` counts below are the `.c` files only; headers are extra. Note that the Makefile compiles every `.c` file under `sys/`, so copy in only the files you mean to build.

| Group | Files | Lines |
|---|---|---|
| mbuf/socket core | `kern/uipc_mbuf.c`, `uipc_mbuf2.c`, `uipc_socket.c`, `uipc_socket2.c`, `uipc_syscalls.c`, `uipc_domain.c`, `uipc_proto.c`, `uipc_usrreq.c` (AF_UNIX, needed for socketpair and passing file descriptors), `sys_socket.c` | 9.9k |
| net/ | `if.c`, `if_ethersubr.c`, `ifq.c`, `if_media.c`, `if_loop.c` | 7.9k |
| routing | `route.c`, `rtsock.c`, `rtable.c`, `art.c` | 6.7k |
| netinet/ | `if_ether.c`, `in.c`, `in_pcb.c`, `in_proto.c`, `ip_input.c`, `ip_output.c`, `ip_icmp.c`, `raw_ip.c`, `udp_usrreq.c`, `in_cksum.c`, `in4_cksum.c`, `ip_id.c`, `igmp.c` (`in.c` calls into it) | 12.2k |
| TCP | `tcp_input.c`, `tcp_output.c`, `tcp_subr.c`, `tcp_timer.c`, `tcp_usrreq.c` | 9.2k |
| support | `crypto/siphash.c` (used by the `in_pcb` hash). For phase 5: `net/bpf.c` and `bpf_filter.c` (2.7k). | 0.2k |

That is about 46k lines, roughly four times the current unoq kernel.

Headers to bring in: `sys/{mbuf,socketvar,protosw,domain,un,unpcb,refcnt,smr,percpu,atomic,event}.h`, plus `net/*.h`, `netinet/*.h` and the `netinet6/{in6,ip6_var,in6_var,nd6}.h` headers. Some headers become shims with OpenBSD's API instead: `pool.h`, `timeout.h`, `task.h`, `mutex.h`, `rwlock.h`, `kstat.h`.

Leave these out: all of `netinet6/*.c`, `ip_carp`, IPsec (`ip_ah`, `ip_esp`, `ip_ipsp`, `ipsec_*`, `ip_spd`, `pfkey*`), `ip_mroute`, `ip_divert`, `ip_gre`, `ip_ipip`, `ip_ipcomp`, `tcp_debug`, `inet_nat64`, `bridge`/`veb`/`vlan`/`trunk`/`aggr`, `pf*` (until phase 6), `pipex`/`ppp*`, `wg`, `toeplitz`, `fq_codel`/`hfsc`, `radix.c` (ART replaces it), `kern_event.c`.

Set these feature switches to off: `NPF`, `NBPFILTER` (until phase 5), `NCARP`, `NVLAN`, `NBRIDGE`, `NKSTAT`, `NSTOEPLITZ`, `NPFSYNC`, `IPSEC`, `MROUTING`, `MPLS` = 0, and leave `INET6` undefined.

**Skipping IPv6 is clean.** The few IPv6 references outside `#ifdef INET6` (`ip6_exthdr_get`, `IPV6_MMTU`, `struct ip6_hdr` in `tcp_input.c`, `tcp_subr.c` and `udp_usrreq.c`) are inline functions or macros in `netinet/ip6.h`, so you need the headers but not the `.c` files. Userland copes: v4 ping only opens an `AF_INET` socket (`sbin/ping/ping.c:279`), and `socket(AF_INET6)` returns EAFNOSUPPORT.

## 2. Kernel facilities

**Locking model.** Keep everything giant-locked. Syscalls, the softnet task thread, timeout callbacks and the taskq threads all run holding `KERNEL_LOCK`. Leave `MULTIPROCESSOR` undefined for network code, which gives `NET_TASKQ`=1 and the single-CPU `percpu.h`.

| Facility | unoq today | Recommendation |
|---|---|---|
| `mtx_*` | `sys/sys/lock.h` spinlock (disables IRQs) | Thin shim: `struct mutex` = spinlock, IPL ignored. Safe from interrupts. |
| rwlock, NET_LOCK, `rwsleep`/`msleep` | none | **Must be a real sleeping lock.** Code holding NET_LOCK sleeps (malloc with M_WAITOK, copyin), and `tsleep` drops the giant lock (`kern_synch.c:tsleep`), so the giant lock alone does not keep NET_LOCK sections serialized. Write about 150 lines: owner/reader count, contended waiters `tsleep` on the lock. `NET_LOCK_SHARED` = read lock. |
| `refcnt_*` | none | Port the ~80 lines from OpenBSD `kern_synch.c`: atomics plus `tsleep` in `refcnt_finalize`. |
| pool(9) | none; `kern_malloc.c:malloc` has buckets only up to 2 KiB | Shim (~250 lines), not `subr_pool.c`. Per-pool free list carved from `uvm_pages_alloc(order)`, 64-byte aligned, honours `PR_NOWAIT`/`PR_ZERO`/hardlimit, ignores `pool_allocator`. Backing the 2048+2 byte `mclsizes` clusters with malloc would waste a whole page each. |
| timeout(9) | none; `hardclock` (`kern_time.c`) has ad-hoc hooks | Shim (~200 lines): tick list checked on CPU 0 in `hardclock`, which wakes a `softclock` kthread that runs callbacks under `KERNEL_LOCK`. Everything then behaves like `TIMEOUT_PROC`, so callbacks may take NET_LOCK. Needs `timeout_set_flags` and `timeout_del_barrier`. |
| task/taskq | `kthread_create` | Shim (~120 lines): a kthread, a TAILQ under a spinlock, and `tsleep`/`wakeup`. `task_add` must be callable from interrupt context; it is, because spinlocks and `wakeup` already are (`ecm_probe.c:probe_input` relies on this). |
| softnet/netisr | — | Comes from `if.c` (`softnet_init`, `if_input_process`) using the taskq shim. No softintr is needed; `schednetisr` is just a `task_add`. |
| SMR / SRP | none | `smr_read_enter`/`leave` do nothing (the kernel does not preempt). `smr_call` queues work for a task that runs one tick later. `smr_barrier` yields. SRP is not used by the in-scope files. |
| percpu/counters | none | Use OpenBSD's own non-MULTIPROCESSOR `percpu.h` branch. |
| ifq/ifiq | none | Port `net/ifq.c` as is. It only needs mutex and task. |
| kstat | none | Off (`NKSTAT`=0). |
| pledge/unveil/ktrace | `kern_misc.c:sys_pledge` returns 0 | Stubs: `pledge_socket`, `pledge_sendit`, `pledge_sockopt`, `pledge_fail`, `pledge_sendfd`/`pledge_recvfd` return 0; `KTRPOINT` is 0. |
| sysctl | `kern_sysctl.c:sys_sysctl` handles kern/hw/vm only | Add a `CTL_NET` case that calls OpenBSD's `net_sysctl`. Port the `sysctl_int_bounded`, `sysctl_bounded_arr`, `sysctl_rdstruct` and `sysctl_struct` helpers. Add `KERN_FILE` (73): netstat finds sockets with `kvm_getfiles(KERN_FILE_BYFILE, DTYPE_SOCKET)` (`usr.bin/netstat/inet.c:150`). |
| file layer | `sys/file.h` has its own `fileops` with `fo_poll`; `kern_descrip.c` has `falloc(void)`/`fd_install` | Thin adaptation layer, `uipc_compat.c`. Add `falloc(p,&fp,&fd)`, `fdinsert`, `fdplock`, `FREF`/`FRELE`. Add to `struct file`: `f_cred`, `f_mtx`, `f_rxfer`/`f_rbytes`/`f_wxfer`/`f_wbytes`. Give `fileops` a `fo_kqfilter` slot. For AF_UNIX file passing (`unp_gc`), add a global list of open files and a socket-to-file lookup. |
| poll | `sys_generic.c:pollscan`; any `wakeup` also wakes `&selchan` | Write `soo_poll` (~40 lines, built on `soreadable`/`sowriteable`). Make `knote_locked` call `wakeup(&selchan)`. Without that, pollers only notice changes on their 100 ms re-check. |
| kqueue | not present (ENOSYS) | Skip. libevent falls back to poll when `kqueue()` fails (`lib/libevent/kqueue.c:kq_init`). The klist calls become stubs. |
| SIGIO | `kern_sig.c:psignal` | Make `sigio_*` no-ops; leave async I/O for later. |
| copyin/out, uio | `kern_copy.c`, `uiomove` | Already there. |
| syscall arguments | handlers take `uint64_t *args` | OpenBSD's `struct sys_*_args` are arrays of `register_t` slots, so `void *v` has the same layout. Generate `sys/syscallargs.h` from `kern/syscalls.master`. `mksyscalls.py`'s regex `^sys_x(` already matches OpenBSD's style. |
| `struct process`, `p->p_p` | not present | Add a small embedded `struct process` with `ps_pid`, `ps_rtableid`, `ps_flags`. Also `kthread_create` and `curproc` wrappers. `suser` exists (`kern_proc.c:115`). |
| bpf | none | Port `bpf.c` in phase 5. dhcpleased opens `/dev/bpf` (`sbin/dhcpleased/bpf.c:138`). Needs a cdevsw entry, a `/dev/bpf` node and a poll function. |
| libkern | `sys/lib/libkern/string.c` only | Add `ffs`/`fls`, `min`/`max`, `timingsafe_bcmp` and similar small helpers. |

Init order, inserted after `sched_init()` in `init_main.c:main`: `mbinit`, `soinit`, `ifinit`, `softnet_init`, `rtable_init`, `loopattach(1)`, `domaininit`. These must run before `autoconf_deferred()`. `lo0` is mandatory, because routes to the machine's own addresses go through it.

## 3. Syscalls

None of these exist in unoq yet: recvmsg 27, sendmsg 28, recvfrom 29, accept 30, getpeername 31, getsockname 32, accept4 93, socket 97, connect 98, bind 104, setsockopt 105, listen 106, recvmmsg 116, sendmmsg 117, getsockopt 118, sendto 133, shutdown 134, socketpair 135, ypconnect 150 (optional).

These exist and only need extending: ioctl 54 (`sys_generic.c`; socket ioctls such as SIOC* and FIONREAD go through `fo_ioctl`), sysctl 202, poll 252, ppoll 109, select 71, pselect 110, fcntl 92, read/write/readv/writev, close, fstat. getrtable 311 and setrtable 310 are stubs; make them read and write `ps_rtableid`. kqueue 269 and kevent 72 stay ENOSYS.

## 4. Phases

**Glue driver for both test paths.** Write one `net/if_frame.c` that attaches a plain Ethernet `ifnet` driven by `output(frame,len)` and `input(frame,len)` callbacks.
- **Receive:** in interrupt context, `MGETHDR`/`MCLGETL` with M_DONTWAIT, `memcpy`, then `if_input`, which goes to `ifiq_input` (mutex plus `task_add`). The protocol work happens in the softnet thread.
- **Transmit:** `if_qstart` dequeues, uses `m_copydata` into a flat buffer, then `ecm_output`. On ENOBUFS, roll the dequeue back. Add a `dwc3` transmit-done hook so `net_kick_tx` can call `ifq_restart`, and a link hook in `net_set_alt` so link changes call `if_link_state_change` (via a task).
- **ECM:** `if_ecm` uses `ecm_input`, `ecm_output` and `ecm_mac` from `dwc3.c` and replaces `ecm_probe.c`.
- **QEMU:** a custom `vionet.c` of about 400 lines, reusing the vring code in `vioblk.c`, with flat 2 KiB buffers and an interrupt handler (`vioblk` polls). It should use `CD_DEFER` so it attaches after network init. I recommend this over OpenBSD's `if_vio.c`: that is 2.2k lines plus `virtio.c` and `virtio_mmio.c` (1.6k) plus a bus_dma emulation, and it would test a different code path from ECM.

| Phase | Work | Test that proves it |
|---|---|---|
| 0 | Fix `tsleep`'s lost wakeup and the DTYPE values. Add the mutex, rwlock, refcnt, pool, timeout and taskq shims. | A kernel self-test at boot: timeouts fire, a task runs, an rwlock blocks and wakes. |
| 1 | mbufs, `ifnet`, Ethernet, ARP, IP, ICMP, loopback, `if_ecm`, `vionet`. Address set at boot from the kernel command line (`inet=10.0.0.2/24`, applied through `in_ioctl(SIOCAIFADDR)`). | Board: `ping 10.0.0.2` from the host over usb0. QEMU: `-netdev dgram`/`socket,udp=` plus a host Python script that sends raw ARP and ICMP echo frames and checks the replies (no root or tap needed). |
| 2 | Socket layer, syscalls, UDP, raw IP, AF_UNIX, `soo_poll`. | OpenBSD `ping 10.0.0.1` from the board; `nc -u` both ways; a socketpair test in `tests/`. |
| 3 | TCP. | `nc -l 1234` on the guest with QEMU slirp `hostfwd=tcp::1234-:1234`; push 100 MB through and check the hash; then sshd. |
| 4 | Routing socket, `CTL_NET` sysctl, `KERN_FILE`, ifioctl. | `ifconfig vio0 inet …`, `route add default`, `netstat -rn`/`-an`/`-s`/`-i`. Then remove the command-line address hack. |
| 5 | bpf and its cdev. **Done 2026-11-19** (QEMU): `net/bpf.c` + `bpf_filter.c`, cloning `/dev/bpf`, dhcpleased/dhcpleasectl/resolvd/tcpdump in the image, DHCP in `/etc/rc`; see known-issues. | dhcpleased gets a lease from slirp's DHCP server (10.0.2.2) and from the host's dnsmasq over ECM. |
| 6 | pf (about 25k lines: `pf.c`, `pf_ioctl`, `pf_norm`, `pf_table`, `pf_lb`, `pf_ruleset`, `pf_if`, `pf_osfp`, `pf_syncookies`) plus `/dev/pf`. | `pfctl -f` loads a rule blocking port 1234; nc to that port fails. |

## 5. Risks and traps

1. **`tsleep` loses wakeups.** It calls `kernel_lock_release_all()` *before* `spin_lock(&sched_lock)`, so a `wakeup` from another CPU in that gap is lost. Socket sleeps (`sbwait`, accept) use no timeout, so the process hangs. Fix: take `sched_lock` and put the thread on the sleep queue first, then drop the giant lock.
2. **Spinlocks must be released in reverse order.** `spin_unlock` restores the interrupt mask saved by *that* lock. If `msleep` releases the mutex while still holding `sched_lock`, interrupts come back on while `sched_lock` is held, and an interrupt that calls `wakeup` deadlocks the CPU. `msleep`/`rwsleep` must manage the interrupt mask explicitly.
3. **Interrupt context and the giant lock.** `KERNEL_LOCK` is recursive per CPU. An interrupt handler that takes it on a CPU already holding it would "succeed" and corrupt state. So interrupt paths (`ecm_input`, vionet receive, `hardclock` timeouts) may only use mutexes, pool `PR_NOWAIT` and `task_add`. Note that `ecm_input` runs with the `dwc3` spinlock held.
4. **`DTYPE_PIPE` is 2 in unoq but 3 in OpenBSD, where 2 is `DTYPE_SOCKET`.** fstat and netstat filter on these values. Renumber before adding sockets.
5. **Userland-visible structs must match exactly.** Userland is compiled from the same `src` headers (`tools/mksysroot.sh`), so the kernel must use the same versions of `net/if.h` (`if_data`, `if_msghdr`), `route.h` (`rt_msghdr`, RTM_VERSION), `sysctl.h` (`kinfo_file`) and `sockio.h`. Mixing OpenBSD revisions breaks getifaddrs and route silently.
6. **mbuf memory and DMA.** Keep the copy into `dwc3`'s bounce buffers at first. For zero-copy later: clusters must be 64-byte aligned (cache invalidation), the `MCLBYTES+2` clusters must not cross a page boundary unless pages are physically contiguous, and addresses come from `va2pa` behind the SMMU identity map. Set `nmbclust` explicitly; the pool shim needs a hardlimit, or a receive flood exhausts memory.
7. **Poll latency.** Without the `knote` → `wakeup(&selchan)` hook, every socket wait in a poll loop takes 100 ms (`pollsleep`), which breaks TCP throughput and ssh responsiveness.
8. **Compiler warnings.** `-Wall -Wextra` and `-Werror=implicit-function-declaration` across 46k imported lines will need extra `-Wno-` flags for `sys/net*`.
9. **AF_UNIX was not optional after all.** dhcpleased and sshd privilege separation pass file descriptors over socketpairs (SCM_RIGHTS), which needs the `unp_gc` file-list shim.
10. **Clock resolution.** At hz=100 a tick is 10 ms, which is too coarse for TCP's minimum retransmit and delayed-ACK times. TCP takes its time from `getnsecuptime()`, so map that to `nsecuptime`.

### Critical Files for Implementation
- /home/user/projects/ardu_q/os/sys/kern/kern_synch.c
- /home/user/projects/ardu_q/os/sys/sys/file.h
- /home/user/projects/ardu_q/os/sys/dev/usb/dwc3.c
- /home/user/projects/ardu_q/os/sys/kern/init_main.c
- /home/user/projects/ardu_q/src/sys/net/if.c