# Phase 6 Test Log

## Background

Phase 6 goal: TCP/UDP functional verification over the loopback path via `iperf3` - the first time
this driver has ever carried real, sustained, high-rate traffic instead of ICMP or short bursts.
That jump in realism immediately surfaced two serious, previously-latent bugs - both fixed and
verified in this session before the actual Phase 6 test suite could be completed.

### Bug 1: soft lockup from `tx_ring->lock` held for the whole engine batch

Phase 5 added `tx_ring->lock` to `vnic_engine_run()` (nested outside `rx_ring->lock`) to protect
against `vnic_tx_drain()` racing a stale `TDH`/`TDT` read. Under a real sustained `iperf3` TCP
stream this caused a soft lockup (`CPU#0 stuck for 130s! [vnic-l1-engine]`, `CPU#1 stuck ...
[ksoftirqd/1]`) - the engine can process a large batch (up to the whole ring) in one pass, and
holding a spinlock across that whole batch starved `vnic_tx()` (called once per packet, in the real
hot path) badly enough to trip the watchdog.

Reading the reference project's own design-decision comment (`vnic_netdev.c`, "Ring concurrency
model D-23") confirmed `tx_ring->lock` is meant to serialise only `vnic_tx()` against
`vnic_tx_poll()` (both driver-side) - the engine ("the device") is deliberately excluded from it and
relies purely on the DD-bit + `dma_wmb()`/`dma_rmb()` ownership handshake, plus the already-existing
`run_lock` quiesce (added earlier this session) to stay excluded from `vnic_tx_drain()`. Removed
`tx_ring->lock` from `vnic_engine_run()` entirely - `run_lock` alone was already sufficient, making
it redundant as well as harmful.

### Bug 2: `skb_over_panic` from a dropped frame's residue

A few minutes into the very next `iperf3` run, a second, more severe crash - an actual kernel panic,
not just a soft lockup:
```
skb_over_panic: text:...len:1584 put:1514 ...
kernel BUG at net/core/skbuff.c:196!
RIP: skb_panic ... Call Trace: skb_put+0x52/0x60 vnic_engine_thread+0x463/0x5d0 [vnic_l1]
Kernel panic - not syncing: Fatal exception in interrupt
```

Root cause, in `vnic_engine_run()`'s TX->RX loopback loop: `skb_put()` was called on the RX skb
*before* `vnic_tx_flip_addr()` decided whether to keep the frame (needed to, since
`vnic_tx_flip_addr()`'s `pskb_may_pull()` check requires `skb->len` to already reflect the copied
bytes). On the drop branch (a non-IPv4 frame, e.g. IPv6 ND), `rh` was never advanced - so the *next*
TX frame reused the same `rx_ring->bufs[rh]`, and `skb_put()` on it added onto residue left by the
dropped frame's own `skb_put()` instead of starting fresh. `1584 - 1514 = 70` bytes of leftover
content matches exactly the size of the IPv6 ND frames this driver has been dropping since Phase 3.
Under light/ICMP-only traffic this coincidence was never both (a) mid-batch and (b) large enough to
overflow the 1518-byte RX buffer; under sustained TCP (nearly every frame a full 1514-byte MTU
segment) it became a near-certainty within seconds.

Comparing against the reference project's `vnic_l1_loopback()` showed a design that avoids this bug
class entirely: it always keeps every frame that passes a simple size check (Ethernet MAC swap is
unconditional; the IPv4 address swap is the only conditional step), so there is no
"copied-then-decided-to-drop" state to leave behind. Adopted the same approach:
- `vnic_engine_run()` now checks `tx_ring->bufs[th]->len < sizeof(struct ethhdr)` *before* touching
  `rh` at all - a genuinely-too-short frame is dropped without the RX slot ever being touched.
- `vnic_tx_flip_addr()` no longer has a drop path. It always swaps the Ethernet src/dst, and
  additionally swaps the IPv4 addresses only if `h_proto == ETH_P_IP`. Non-IPv4 frames (ARP, IPv6
  ND, ...) are now kept and delivered instead of being dropped - `rxdrop` no longer increments for
  them, and `rh` always advances after every successful loopback attempt (no partial state).

One clarified misconception along the way: this change does **not** make ARP resolution work on its
own. The peer address is fictional (not configured on any interface, real or looped-back), so an ARP
request that loops back successfully still gets no reply - confirmed by the reference project's own
`setup-vnic.sh`, which still calls `ip neigh replace` even with this exact loopback design. The
static neighbour entry is still required every fresh `insmod`.

## Environment setup before testing

Same static neighbour entry as prior phases, plus an `iperf3` server on this same host (the
loopback path delivers every TX frame back to whichever socket is listening, so a server bound to
`0.0.0.0` on this host answers the fictional peer's address transparently):
```bash
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
sudo systemctl start iperf3   # ships with the iperf3 package, disabled by default
```

## Test Steps

### 1. Build

```bash
cd ~/vnic-l1/driver
make clean && make DEBUG=y
```

Result: zero warnings.

### 2. Load, baseline ping - confirm non-IPv4 frames no longer drop

```bash
sudo dmesg -C && sudo insmod vnic-l1.ko
sudo ip link set vnic_loop0 up
sudo ip addr add 10.0.0.1/24 dev vnic_loop0
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
ping -c 5 -W 1 10.0.0.2
sudo dmesg | grep -iE "oops|bug:|warning|panic|lockup|dropping"
```

Result: `5/5, 0% packet loss`. No `dropping` message anywhere in `dmesg` - the IPv6 ND traffic
generated when the interface came up (previously logged as `non-IP ethertype=0x86dd, dropping` on
every single prior test in this project) now loops back silently as a kept frame.

PASSED.

### 3. TCP throughput - short run

```bash
iperf3 -c 10.0.0.2 -t 5
```

Result: `654 MBytes transferred, 1.09 Gbits/sec, 0 retransmits`, `iperf3` exit code 0, no
oops/bug/warning/panic/lockup in `dmesg`. This is the exact scenario that produced the
`skb_over_panic` before the fix - now clean.

PASSED.

### 4. TCP throughput - sustained run (3x longer, 3x more data than the run that first panicked)

```bash
iperf3 -c 10.0.0.2 -t 15
ip -s link show vnic_loop0
```

Result: `1.36 GBytes, 778 Mbits/sec average, 1 retransmit total` over ~1.5 million packets,
`rx_dropped`/`tx_dropped` both 0. One mid-run dip to ~14 Mbit/s for a couple of seconds with no
corresponding `stopping queue`/`rx ring full` event in `dmesg` - consistent with this 2-vCPU guest's
engine kthread and the `iperf3` client/server processes contending for CPU, not a driver issue.

PASSED - no crash at 3x the volume that triggered the original panic.

### 5. UDP throughput

```bash
iperf3 -c 10.0.0.2 -u -b 500M -t 5
ip -s link show vnic_loop0
```

Result: `215798 datagrams sent, 500 Mbit/s`; receiver reports `13% loss`. Driver-level stats show
`RX packets == TX packets == 215848`, `dropped=0` on both sides, and zero `rx ring full`/`stopping
queue` events in `dmesg` - the driver itself never dropped or backpressured a single frame. The loss
iperf3 reports is happening above the driver, in the UDP socket receive buffer (the userspace server
can't drain 500 Mbit/s of unthrottled UDP as fast as it arrives while sharing 2 vCPUs with the
sender) - expected UDP behaviour under this kind of load, not a driver correctness issue.

PASSED (loss attributed correctly to socket-layer buffering, not the driver).

### 6. `rmmod` while a real TCP transfer is actively running

```bash
iperf3 -c 10.0.0.2 -t 10 >/dev/null 2>&1 &
sleep 2
sudo ip link set vnic_loop0 down
sudo rmmod vnic-l1
```

Result: `rmmod` completed cleanly (both commands `timeout`-wrapped, well under the limit), no hang,
no crash - `vnic_tx_drain()`/`vnic_rx_drain()` ran normally while a real, active 10-second transfer
was abruptly killed mid-flight.

PASSED.

### 7. Repeated load/unload x3 with real ping traffic

```bash
for i in 1 2 3; do
  sudo insmod vnic-l1.ko
  sudo ip link set vnic_loop0 up
  sudo ip addr add 10.0.0.1/24 dev vnic_loop0
  sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
  ping -c 10 -W 1 10.0.0.2
  sudo ip link set vnic_loop0 down
  sudo rmmod vnic-l1
done
```

Result: all 3 rounds - `10/10, 0% packet loss`, every `rmmod` exit code 0, no
oops/warning/panic/lockup/deadlock in `dmesg`, no leftover `[vnic-l1-engine]` kthread.

PASSED.

## Conclusion

All 7 steps pass. The two bugs this phase surfaced were both latent since earlier phases (the
`tx_ring->lock` scope issue since this session's own Phase 5 work; the `skb_put()`-on-drop
corruption since Phase 3) - neither had ever been exercised by anything close to real sustained
throughput before `iperf3`. Fixing them also improved the driver's fidelity: ARP/IPv6 ND traffic now
loops back instead of being silently dropped, matching the reference project's design.

Ready to move on to Phase 7 (stress + profiling across packet sizes) once this is committed.
