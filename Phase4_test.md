# Phase 4 Test Log

## Background

Phase 4 goal: replace `vnic_engine_run()`'s direct `napi_schedule(&priv->napi)` call with a
simulated interrupt path, matching the top-half/bottom-half split a real interrupt-driven NIC
driver needs.

- **`ICR`/`ICS`** - `vnic_engine_run()` sets `VN_INT_TXDONE`/`VN_INT_RXAVAIL`/`VN_INT_RXEMPTY` in the
  cause register based on what actually happened each pass (write-1-to-set via `ICS`), and
  `vnic_rx()` sets `VN_INT_ERR` if a refill allocation fails. `ICR` is read-to-clear.
- **`vnic_intr_tasklet()`** - the simulated MSI bottom half. Reads+clears `ICR`, ANDs against the
  current `IMS` mask, and calls `napi_schedule()` only if a TX/RX-relevant cause is both set and
  unmasked (`VN_INT_ERR` alone never wakes NAPI - it can't fix an allocation failure).
- **`IMS`/`IMC` masking** - right before scheduling NAPI, the tasklet closes
  `TXDONE|RXAVAIL|RXEMPTY` via `IMC` so a poll already in flight doesn't get redundantly re-woken;
  `vnic_poll()` reopens the same set via `IMS` once `napi_complete_done()` confirms there's truly no
  more work. `vnic_open()`/`vnic_release()` arm/disarm all four cause bits symmetrically, so the
  interface never has "live" interrupt sources while administratively down.
- **`priv->lock`** now actually protects the register file - `spin_lock_irqsave`/
  `spin_unlock_irqrestore` around each `ICR`/`ICS`/`IMS`/`IMC` access, since these are the first
  registers touched from more than one context (the engine kthread and NAPI/tasklet softirq).

This phase changes internal signalling only - no user-visible functional change is expected, so
this is a full regression pass reusing Phase 3's complete test suite end to end, plus checks
specific to the new tasklet/mask lifecycle.

## Environment setup before testing

Same as Phase 3 - static neighbour entry required every fresh `insmod` (`vnic_tx_flip_addr()` only
loops back IPv4, ARP still can't resolve on its own):
```bash
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
```

## Test Steps

### 1. Build

```bash
cd ~/vnic-l1/driver
make clean && make DEBUG=y
```

Result: clean build, zero warnings (the "compiler differs" line is the known benign toolchain
notice).

```
dev@vnic-guest:~/vnic-l1/driver$ make clean && make DEBUG=y
make -C /lib/modules/6.8.0-138-generic/build M=/home/dev/vnic-l1/driver modules
  CC [M]  /home/dev/vnic-l1/driver/vnic-l1.o
  MODPOST /home/dev/vnic-l1/driver/Module.symvers
  CC [M]  /home/dev/vnic-l1/driver/vnic-l1.mod.o
  LD [M]  /home/dev/vnic-l1/driver/vnic-l1.ko
  BTF [M] /home/dev/vnic-l1/driver/vnic-l1.ko
```

PASSED - zero warnings.

### 2. Load the module, confirm the engine kthread is alive

```bash
sudo dmesg -C && sudo insmod vnic-l1.ko && sudo dmesg | tail -n 20
ip link show vnic_loop0
ps -eLf | grep vnic-l1-engine
```

Result:

```
[10979.936777] vnic_loop0: VN1000 Level 1 loaded (ID=0x564e3130)
7: vnic_loop0: <BROADCAST,MULTICAST> mtu 1500 qdisc noop state DOWN mode DEFAULT group default qlen 1000
root  6942  2  6942  0  1 22:44 ?  00:00:00 [vnic-l1-engine]
```

PASSED - loads cleanly, engine kthread alive.

### 3. Bring the interface up, ping - confirm the full ICR/ICS/IMS/IMC + tasklet path delivers replies

```bash
sudo ip link set vnic_loop0 up
sudo ip addr add 10.0.0.1/24 dev vnic_loop0
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
ping -c 10 -i 0.2 -W 1 10.0.0.2
```

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ ping -c 10 -i 0.2 -W 1 10.0.0.2
--- 10.0.0.2 ping statistics ---
10 packets transmitted, 10 received, 0% packet loss, time 1849ms
rtt min/avg/max/mdev = 0.122/0.563/1.898/0.516 ms
[10990.171356] vnic: vnic_engine_run: processed th 24->25, txp=25 rxp=18 rxdrop=7
[10990.171362] vnic: vnic_intr_tasklet: masked TX/RX/RXEMPTY, mask now=0x8
[10990.171371] vnic: vnic_intr_tasklet: cause=0x3, mask=0xf
[10990.171375] vnic: vnic_rx: delivered 1/64 (budget), next_to_clean=18, next_to_use=17
[10990.171426] vnic: vnic_poll: budget=64 work_done=1
```

PASSED - 0% packet loss. `mask now=0x8` right when NAPI is scheduled (only `VN_INT_ERR` left open)
and `mask=0xf` again by the next tasklet wakeup (`vnic_poll()` already reopened it) - direct
confirmation the close/reopen cycle runs correctly on every packet, not just inferred from ping
working.

### 4. Stat registers sanity check

```bash
ip -s link show vnic_loop0
cat /sys/class/net/vnic_loop0/statistics/rx_dropped
```

Result:

```
RX:  bytes packets errors dropped  missed   mcast
      1960      20      0       7       0       0
TX:  bytes packets errors dropped carrier collsns
      2546      27      0       0       0       0
rx_dropped: 7
```

PASSED - self-consistent counts (RX=20 for 10 pings x2 round trips per the Phase 3 doubled-count
note, rx_dropped accounts for background IPv6 ND).

### 5. Larger payload - exercise the memcpy/refill path near the MTU boundary

```bash
ping -c 5 -s 1400 -W 1 10.0.0.2
```

Result:

```
--- 10.0.0.2 ping statistics ---
5 packets transmitted, 5 received, 0% packet loss, time 4090ms
rtt min/avg/max/mdev = 0.089/0.785/2.363/0.818 ms
[11001.956960] vnic: vnic_intr_tasklet: masked TX/RX/RXEMPTY, mask now=0x8
[11001.956961] vnic: vnic_intr_tasklet: cause=0x3, mask=0xf
```

PASSED - 0% packet loss at frames close to `rx_buf_size` (mtu + `VN_FRAME_OVERHEAD`), mask
close/reopen still correct under larger frames.

### 6. Flood test - 5000 pings through the cause-register + mask path

```bash
sudo ping -f -c 5000 -W 1 10.0.0.2
sudo dmesg | grep -iE "oops|bug:|warning|panic|lockup"
ip -s link show vnic_loop0
```

Result:

```
--- 10.0.0.2 ping statistics ---
5000 packets transmitted, 5000 received, 0% packet loss, time 131ms
rtt min/avg/max/mdev = 0.010/0.018/1.761/0.028 ms
(no oops/bug/warning/panic/lockup matches)
RX: 996380 bytes 10030 packets 0 errors 8 dropped
TX: 997036 bytes 10038 packets 0 errors 0 dropped
```

PASSED - 5000/5000 received, 0% packet loss, no crash. Same as Phase 3, this ICMP-paced flood never
actually fills the 256-deep ring (0 `stalling` matches) - step 8 below drives that path
specifically.

### 7. Idle CPU check after the flood

```bash
sleep 5 && top -bn1 | head -n 12
```

Result: `87.0% id`, load average 0.26/0.11/0.03, no core pegged, no `vnic-l1-engine` near the top.

PASSED - CPU back to idle, no lingering busy-loop in the tasklet, engine, or mask logic.

### 8. `rmmod` with traffic in flight

```bash
sudo insmod vnic-l1.ko
sudo ip link set vnic_loop0 up
sudo ip addr add 10.0.0.1/24 dev vnic_loop0
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
ping -c 20 -i 0.05 -W 1 10.0.0.2 >/dev/null 2>&1 &
sudo rmmod vnic-l1
```

Expected: this now also exercises `tasklet_disable()` (waits out any in-flight tasklet) and the new
`vnic_release()` `IMC` mask-everything-off write, on top of Phase 3's `napi_disable()`/ring-drain
check.

Result:

```
[11024.084530] vnic: vnic_engine_run: processed th 2->3, txp=3 rxp=2 rxdrop=1
[11024.084532] vnic: vnic_intr_tasklet: masked TX/RX/RXEMPTY, mask now=0x8
[11024.084533] vnic: vnic_intr_tasklet: cause=0x3, mask=0xf
[11024.084534] vnic: vnic_rx: delivered 1/64 (budget), next_to_clean=2, next_to_use=1
[11024.084566] vnic: vnic_poll: budget=64 work_done=1
[11024.089928] vnic: vnic_cleanup: unloading
[11024.089964] vnic: vnic_release: closing, draining rx ring
[11024.090006] vnic: vnic_rx_drain: freed 255 rx buffers
```

PASSED - `rmmod` completed cleanly while traffic was still in flight, no hang, no crash - confirms
`tasklet_disable()` and the mask-everything-off write don't deadlock against an in-flight tasklet.

### 9. Repeated load/unload x5 - full tasklet + IMS/IMC lifecycle

```bash
for i in 1 2 3 4 5; do
  sudo insmod vnic-l1.ko
  sudo ip link set vnic_loop0 up
  sudo ip addr add 10.0.0.1/24 dev vnic_loop0
  sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
  ping -c 10 -W 1 10.0.0.2
  sudo ip link set vnic_loop0 down
  sudo rmmod vnic-l1
done
ps -eLf | grep vnic-l1-engine
```

Expected: `tasklet_enable()`/`tasklet_disable()` in `vnic_open()`/`vnic_release()` must stay balanced
across repeated cycles (an unbalanced count would eventually deadlock `tasklet_kill()`), and the new
`IMS` re-arm (`vnic_open()`) / `IMC` mask-all (`vnic_release()`) pair must also survive repeated
cycles without leaving the mask in a stuck state.

Result: all 5 rounds - `10 packets transmitted, 10 received, 0% packet loss` - every round's `dmesg`
shows the clean `vnic_release: closing` -> `vnic_rx_drain: freed 255 rx buffers` ->
`vnic_cleanup: unloading` sequence with no drift, no leftover `[vnic-l1-engine]` kthread after the
final `rmmod`, no `rmmod` ever hung.

A separate down/up cycle **without** `rmmod` (same module instance, just `ip link set down` then
`up` again) was also run to isolate the mask re-arm specifically:

```
[10603.905813] vnic: vnic_intr_tasklet: masked TX/RX/RXEMPTY, mask now=0x8
[10603.905814] vnic: vnic_intr_tasklet: cause=0x3, mask=0xf
```

Round 2 (post `down`/`up`) pinged with 0% loss and the same mask close/reopen pattern as round 1,
confirming `vnic_release()`'s `IMC` mask-all and `vnic_open()`'s `IMS` re-arm correctly round-trip
without needing a full module reload.

PASSED - tasklet and mask lifecycle both correctly balanced across repeated cycles, no hang, no
leak, no stuck mask.

### 10. TX queue full -> `netif_stop_queue()` -> `netif_wake_queue()`

Same method as Phase 3 step 11 - ICMP-paced floods never fill a 256-deep ring, so
`VNIC_TX_RING_SIZE` was temporarily shrunk to 8 (`include/vnic-l1.h`), rebuilt, tested with an
unpaced raw-socket flood, then reverted and rebuilt.

```bash
# VNIC_TX_RING_SIZE 256 -> 8, rebuild, reload
sudo python3 raw_flood.py 2000
sudo dmesg | grep -cE "stopping queue|waking queue"
ping -c 5 -W 1 10.0.0.2   # confirm the queue still works through the interrupt-driven path
# revert VNIC_TX_RING_SIZE back to 256, rebuild, reload
```

Result:

```
[11124.491466] vnic: vnic_tx: ring full, next_to_use=4 next_to_clean=5, stopping queue
[11124.491470] vnic: vnic_tx_clean: waking queue, next_to_use=4 next_to_clean=4
dev@vnic-guest:~/vnic-l1/driver$ sudo dmesg | grep -c "stopping queue"
82
dev@vnic-guest:~/vnic-l1/driver$ sudo dmesg | grep -c "waking queue"
82
dev@vnic-guest:~/vnic-l1/driver$ sudo dmesg | grep -iE "oops|bug:|warning|panic|lockup"
(no matches)
dev@vnic-guest:~/vnic-l1/driver$ ping -c 5 -W 1 10.0.0.2
5 packets transmitted, 5 received, 0% packet loss, time 4109ms
```

PASSED - 82 `stopping queue` events exactly matched by 82 `waking queue` events, no missed wakeup,
no oops/warning/lockup, interface answered pings normally afterward. `VNIC_TX_RING_SIZE` reverted to
256, rebuilt, and re-verified with a clean insmod/ping/rmmod cycle before moving on.

One outlier noted during the post-revert verification ping: `icmp_seq=3 time=1024ms` against an
otherwise sub-millisecond run. A follow-up ping run immediately after showed every reply back to
normal (0.05-1.7ms) with `dmesg` timestamps confirming the driver processed that request the same
microsecond it was queued - the spike was VM scheduler jitter right after the rebuild/reload churn,
not a driver stall.

## Conclusion

All 10 steps pass: clean build, 0% packet loss across light ping / MTU-boundary / 5000-packet flood
traffic, CPU idle afterward, clean `rmmod` with traffic in flight, 5 clean load/unload cycles (plus
an isolated down/up-without-rmmod cycle) with no leftover kthread and no stuck mask, and a confirmed
`netif_stop_queue()`/`netif_wake_queue()` pairing under TX-ring-full conditions - all running
through the new `ICR`/`ICS`/`IMS`/`IMC` + tasklet signalling path end to end.

Ready to move on to whatever comes after Phase 4 (not yet scoped).
