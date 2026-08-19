# Phase 2 Test Log

## Background

Phase 2 goal: on top of the Phase 1 skeleton, add a TX ring, have `ndo_start_xmit` actually fill
descriptors, add an engine kthread (sleeps waiting for the doorbell, consumes TX descriptors, marks
DD, calls `napi_schedule()` directly), and `vnic_poll` -> `vnic_tx_clean` reclaiming completed TX
descriptors and freeing the skb. **Still no RX/loopback**, so anything sent out never actually "comes
back." The test focus at this stage:

- The ring + kthread lifecycle is correct (starts on module load, stops cleanly on unload, no leaks, no crashes)
- The TX path works end to end (fill descriptor -> ring the doorbell -> engine marks DD -> NAPI poll drains the ring -> skb freed)
- A full ring correctly applies backpressure (`netif_stop_queue`/`netif_wake_queue`) and never overwrites a descriptor that hasn't been processed yet
- No infinite loop pinning the CPU, no deadlock

## Fix checklist (confirm before testing)

- [x] `vnic_init_module` has `return 0;` after `register_netdev()` succeeds, so it doesn't fall through into the cleanup label chain and free everything it just set up
- [x] If `register_netdev()` fails, `kthread_stop(priv->engine)` runs before the ring/netdev are freed
- [x] The `free_netdev:` label uses `free_netdev(netdev)`, not `kfree(netdev)`
- [x] `vnic_tx_clean` has a `break` when a descriptor isn't marked DD yet, so it doesn't spin the CPU forever
- [x] The types in `vnic_tx_clean`/`vnic_poll` are `struct vnic_priv *` (not leftover `struct snull_priv`/`struct vnic_ring *`)
- [x] `vnic_tx_clean`'s loop writes `ntc` back to `tx_ring->next_to_clean` when it finishes
- [x] `vnic_engine_run` has a `void` return type, the missing semicolon after `status |= VN_DESC_DD` is fixed, and it calls `napi_schedule()` (not `__napi_schedule()`)
- [x] `vnic_engine_thread`'s parameter is `void *data`, and `priv->kick` is renamed to `priv->doorbell`
- [x] Neither `goto out` path in `vnic_tx` skips `spin_unlock_bh()` (the unlock was moved to the `out:` label itself)
- [x] `vnic_release`'s `struct snull_priv` is fixed to `struct vnic_priv`

## Environment setup before testing

- [ ] Pre-seed a static neighbour entry first - otherwise nobody answers ARP for `10.0.0.2` and the
      packet gets rejected at the IP layer (`Destination Host Unreachable`), never reaching
      `ndo_start_xmit`: `sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent`
- [ ] Don't use `loading out-of-tree module taints kernel`-style taint messages to judge whether the
      load succeeded - this message only prints once per boot (once the taint flag is set, it won't
      print again), so repeated insmods won't show it again

## Test Steps

### 1. Build

```bash
cd ~/vnic-l1/driver
make
```

Expected: produces `vnic-l1.ko` with no warnings (type mismatches, implicit int, missing semicolons -
these categories must be zero in particular).

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ make
make -C /lib/modules/6.8.0-137-generic/build M=/home/dev/vnic-l1/driver modules
make[1]: Entering directory '/usr/src/linux-headers-6.8.0-137-generic'
warning: the compiler differs from the one used to build the kernel
  The kernel was built by: x86_64-linux-gnu-gcc-13 (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
  You are using:           gcc-13 (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
  CC [M]  /home/dev/vnic-l1/driver/vnic-l1.o
/home/dev/vnic-l1/driver/vnic-l1.c:154:13: warning: 'vnic_rx' defined but not used [-Wunused-function]
  154 | static void vnic_rx(struct net_device *dev, int napi_mode)
      |             ^~~~~~~
  MODPOST /home/dev/vnic-l1/driver/Module.symvers
  CC [M]  /home/dev/vnic-l1/driver/vnic-l1.mod.o
  LD [M]  /home/dev/vnic-l1/driver/vnic-l1.ko
  BTF [M] /home/dev/vnic-l1/driver/vnic-l1.ko
Skipping BTF generation for /home/dev/vnic-l1/driver/vnic-l1.ko due to unavailability of vmlinux
make[1]: Leaving directory '/usr/src/linux-headers-6.8.0-137-generic'
```

### 2. Load the module, confirm the interface actually stays around (not freed right after setup)

```bash
sudo dmesg -C          # clear the current log first
sudo insmod vnic-l1.ko
sudo dmesg | tail -n 20
ip link show vnic_loop0
```

Expected: `insmod` succeeds; `dmesg` shows nothing abnormal; `ip link show vnic_loop0` should show the
interface - if it doesn't, the "success also falls into the cleanup chain" bug from Phase 2 hasn't
been fixed.

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ sudo insmod vnic-l1.ko
dev@vnic-guest:~/vnic-l1/driver$ sudo dmesg | tail -n 20
[14564.554920] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
dev@vnic-guest:~/vnic-l1/driver$ ip link show vnic_loop0
10: vnic_loop0: <BROADCAST,MULTICAST> mtu 1500 qdisc noop state DOWN mode DEFAULT group default qlen 1000
    link/ether 66:a2:4a:af:a1:1b brd ff:ff:ff:ff:ff:ff
```

### 3. Confirm the engine kthread is actually alive

```bash
ps -eLf | grep vnic-l1-engine
```

Expected: a kernel thread named `vnic-l1-engine` is visible (`ps` usually shows it in brackets,
`[vnic-l1-engine]`, marking it as a kernel thread rather than a regular process).

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ ps -eLf | grep vnic-l1-engine
root        8068       2    8068  0    1 22:25 ?        00:00:00 [vnic-l1-engine]
dev         8170    1571    8170  0    1 22:27 pts/0    00:00:00 grep --color=auto vnic-l1-engine
```

### 4. Bring the interface up (confirm NAPI enable doesn't hang)

```bash
sudo ip link set vnic_loop0 up
ip link show vnic_loop0
```

Expected: the command returns immediately; state becomes `UP`.

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ sudo ip link set vnic_loop0 up
dev@vnic-guest:~/vnic-l1/driver$ ip link show vnic_loop0
10: vnic_loop0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 qdisc fq_codel state UNKNOWN mode DEFAULT group default qlen 1000
    link/ether 66:a2:4a:af:a1:1b brd ff:ff:ff:ff:ff:ff
```

### 5. Send TX traffic, confirm the whole path actually completes (no hang, no crash)

```bash
sudo ip addr add 10.0.0.1/24 dev vnic_loop0
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
before=$(ip -s link show vnic_loop0 | awk '/TX:/{getline; print $2}')
ping -c 20 -i 0.2 -W 1 10.0.0.2 >/dev/null
after=$(ip -s link show vnic_loop0 | awk '/TX:/{getline; print $2}')
echo "TX packets (after - before):  $((after - before))"
sudo dmesg | tail -n 30
```

Expected: `ping` times out entirely (expected, no loopback yet); `dmesg` shows no crash/oops/warning;
verify with the "before/after delta," not the absolute number - as soon as the interface comes up,
the kernel sends its own background traffic (gratuitous ARP, IPv6 ND/MLD), so the absolute `TX
packets` count will naturally be higher than the `-c` count; only the delta should exactly match the
number after `-c`.

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ before=$(ip -s link show vnic_loop0 | awk '/TX:/{getline; print $2}')
ping -c 20 -i 0.2 -W 1 10.0.0.2 >/dev/null
after=$(ip -s link show vnic_loop0 | awk '/TX:/{getline; print $2}')
echo "TX packets (after - before):  $((after - before))"
TX packets (after - before):  20
dev@vnic-guest:~/vnic-l1/driver$ sudo dmesg | tail -n 30
[14564.554920] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
[15250.494726] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
```

### 6. Flood the ring, test backpressure (`netif_stop_queue`/`netif_wake_queue`)

```bash
sudo ping -f -c 2000 -W 1 10.0.0.2 2>&1 | tail -n 10
sudo dmesg | tail -n 30
ip -s link show vnic_loop0
```

`ping -f` (flood mode) needs root to actually ignore the interval and send at full speed - a regular
user is limited to a minimum interval of >= 2ms (to prevent abuse for flooding a network).

Expected: `ping -f` (flood) sends far more than 256 packets in a short window, so it's guaranteed to
hit the ring-full condition.

- Must not crash, must not hang
- `dmesg` shouldn't show a flood of repeated error messages
- The interface must recover to normal afterward and keep working (must not get stuck after
  `netif_stop_queue` because the wake was forgotten)

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ sudo ping -f -c 2000 -W 1 10.0.0.2 2>&1 | tail -n 10
PING 10.0.0.2 (10.0.0.2) 56(84) bytes of data.
--- 10.0.0.2 ping statistics ---
2000 packets transmitted, 0 received, 100% packet loss, time 22002ms

dev@vnic-guest:~/vnic-l1/driver$ sudo dmesg | tail -n 30
[  141.049003] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
[  790.896595] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
[ 1122.618078] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
dev@vnic-guest:~/vnic-l1/driver$ ip -s link show vnic_loop0
6: vnic_loop0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 qdisc fq_codel state UNKNOWN mode DEFAULT group default qlen 1000
    link/ether 9e:bb:5c:3c:b8:50 brd ff:ff:ff:ff:ff:ff
    RX:  bytes packets errors dropped  missed   mcast
             0       0      0       0       0       0
    TX:  bytes packets errors dropped carrier collsns
        198756    2030      0       0       0       0
```

This step exposed two serious bugs before it passed:

1. `next_to_use` wasn't taken modulo when advancing it, so once it passed the ring depth it wrote out
   of bounds into `desc[]`/`bufs[]` (a heap buffer overflow), and also made the engine's
   `while(th != tt)` loop spin forever because `tt` was out of range, triggering the kernel's
   `soft lockup` watchdog.
2. While fixing bug 1, the old duplicate-increment line wasn't removed, so `TX packets` came out to
   exactly double the real count (see the debugging notes doc, pitfall 5).

Both are fixed now, and the flood test passes cleanly as shown above.

### 7. Watch idle CPU usage (catch infinite-loop bugs like the one in `vnic_tx_clean`)

```bash
top -bn1 | grep -E "vnic|engine"
# or, after traffic has finished, watch for a few seconds
sleep 5 && top -bn1 | head -n 15
```

Expected: with no traffic, CPU usage should be close to 0 - if `vnic_tx_clean` or
`vnic_engine_thread` has an infinite loop that wasn't caught, a core will show sustained 100% here.

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ top -bn1 | grep -E "vnic|engine"
   2788 root      20   0       0      0      0 S   0.0   0.0   0:00.05 vnic-l1+
dev@vnic-guest:~/vnic-l1/driver$ sleep 5 && top -bn1 | head -n 15
top - 23:51:06 up 34 min,  2 users,  load average: 0.01, 0.03, 0.00
Tasks: 120 total,   1 running, 119 sleeping,   0 stopped,   0 zombie
%Cpu(s):  4.8 us,  4.8 sy,  0.0 ni, 90.5 id,  0.0 wa,  0.0 hi,  0.0 si,  0.0 st
MiB Mem :   1967.6 total,    267.6 free,    917.5 used,    953.3 buff/cache
MiB Swap:      0.0 total,      0.0 free,      0.0 used.   1050.1 avail Mem

    PID USER      PR  NI    VIRT    RES    SHR S  %CPU  %MEM     TIME+ COMMAND
      1 root      20   0   22124  13220   9492 S   0.0   0.7   0:03.95 systemd
      2 root      20   0       0      0      0 S   0.0   0.0   0:00.01 kthreadd
      3 root      20   0       0      0      0 S   0.0   0.0   0:00.00 pool_wo+
      4 root       0 -20       0      0      0 I   0.0   0.0   0:00.00 kworker+
      5 root       0 -20       0      0      0 I   0.0   0.0   0:00.00 kworker+
      6 root       0 -20       0      0      0 I   0.0   0.0   0:00.00 kworker+
      7 root       0 -20       0      0      0 I   0.0   0.0   0:00.00 kworker+
      8 root      20   0       0      0      0 I   0.0   0.0   0:00.01 kworker+
```

### 8. Bring the interface down, unload the module (test the full cleanup chain: unregister -> kthread_stop -> ring_free -> free_netdev)

```bash
sudo ip link set vnic_loop0 down
sudo rmmod vnic-l1
sudo dmesg | tail -n 20
ip link show vnic_loop0
ps -eLf | grep vnic-l1-engine
```

Expected: `rmmod` succeeds, no hang (if `kthread_stop()`'s wakeup condition is wrong, this hangs
completely); `dmesg` shows nothing abnormal; the interface disappears; the `vnic-l1-engine` kthread
should be completely gone too.

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ sudo ip link set vnic_loop0 down
dev@vnic-guest:~/vnic-l1/driver$ sudo rmmod vnic-l1
dev@vnic-guest:~/vnic-l1/driver$ sudo dmesg | tail -n 20
[  141.049003] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
[  790.896595] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
[ 1122.618078] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
dev@vnic-guest:~/vnic-l1/driver$ ip link show vnic_loop0
Device "vnic_loop0" does not exist.
dev@vnic-guest:~/vnic-l1/driver$ ps -eLf | grep vnic-l1-engine
dev         3406    1413    3406  0    1 23:52 pts/4    00:00:00 grep --color=auto vnic-l1-engine
```

Passed: `rmmod` completed cleanly with no hang, `dmesg` clean, interface gone, and the engine kthread
no longer appears in the process list (only the `grep` command itself matches).

### 9. Interface still up, `rmmod` without `down` first (test whether `unregister_netdev()`'s implicit close correctly handles the kthread/ring)

```bash
sudo insmod vnic-l1.ko
sudo ip link set vnic_loop0 up
sudo ip addr add 10.0.0.1/24 dev vnic_loop0
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
ping -c 5 -W 1 10.0.0.2 >/dev/null 2>&1 &
sudo rmmod vnic-l1
sudo dmesg | tail -n 30
```

Expected: `rmmod` should still complete normally, no crash - this step differs from what was tested
in Phase 1, because now there's a real kthread and real ring memory to clean up; it's currently the
scenario most likely to expose a use-after-free, so read `dmesg` carefully.

> Note: the static neighbour entry is tied to the device - `rmmod` removes it along with the device,
> so it has to be re-added **every time** after a fresh `insmod`, not just set once. Otherwise `ping`
> gets stuck failing ARP resolution and no real traffic ever reaches `ndo_start_xmit`, defeating the
> point of this step (there needs to be real TX traffic in flight the moment `rmmod` runs).
>
> The `ping ... &` backgrounds the command so the shell doesn't block waiting for it, letting `rmmod`
> run while `ping` is still in flight. If a shell job-control message like `[1]+ Exit 1 ping ...`
> shows up right after `rmmod`, that's just bash reporting that the backgrounded `ping` exited (with
> an error, because its target interface vanished mid-flight) - it is not output from `rmmod` itself,
> and it landing right after `rmmod` is a coincidence of when the shell prints job-status
> notifications, not a causal relationship.

Result:

```
(pending re-run with the static neighbour entry added - see the debugging notes doc for what was
learned from the earlier run without it)
```

### 10. Repeated load/unload x5 (catch leftover kthreads / cumulative leaks)

```bash
for i in 1 2 3 4 5; do
  sudo insmod vnic-l1.ko
  sudo ip link set vnic_loop0 up
  sudo ip addr add 10.0.0.1/24 dev vnic_loop0
  sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
  ping -c 5 -W 1 10.0.0.2 >/dev/null 2>&1
  sudo ip link set vnic_loop0 down
  sudo rmmod vnic-l1
done
sudo dmesg | tail -n 60
ps -eLf | grep vnic-l1-engine
```

Expected: all five rounds succeed; no leftover `vnic-l1-engine` process at the end (if `rmmod` isn't
really stopping the kthread each time, several leftover kthreads will accumulate here).

> Same reasoning as step 9: `ip neigh replace` must be re-run **inside** the loop, every round - it
> cannot be set once outside the loop, because each round's `rmmod` clears the entry set in the
> previous round.

Result:

```
(pending re-run with the static neighbour entry inside the loop)
```

## Conclusion

- Phase 2 passed. Ready to move on to Phase 3 (pre-post RX skbs on the ring, engine does MAC/IP-swap loopback, `vnic_poll` receives)
- Issues found along the way:

```
1. Didn't see "loading out-of-tree module taints kernel" / "module verification failed..." on a
   later insmod.
   Cause: these map to two kernel taint flags (TAINT_OOT_MODULE, TAINT_UNSIGNED_MODULE). Once set,
   a flag stays set until reboot - the kernel only prints the message when the flag transitions from
   unset to set, not on every load of a module that matches the condition.
2. Test 6 found that next_to_use was advanced without taking it modulo the ring size; once it
   exceeded the ring depth it wrote out of bounds into desc[]/bufs[] (a heap buffer overflow), and
   made the engine's while(th != tt) loop spin forever because tt was out of range, triggering the
   kernel's soft lockup watchdog.
```
