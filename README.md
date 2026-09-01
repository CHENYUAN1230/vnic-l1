# vnic-l1

A from-scratch Linux kernel network driver, built as a hands-on exercise in NIC driver development —
descriptor rings, ownership handshakes, NAPI, and kthread lifecycle management — starting from Linux
Device Drivers 3rd Edition's `snull` example and rewritten around a modern descriptor-ring model.

## What this is

`vnic-l1` registers a single virtual network interface (`vnic_loop0`) backed by a fake BAR0-style
register file (`priv->regs[]`) and an in-kernel **engine kthread** that plays the role of the
hardware. The driver never touches the "device" directly — it only reads and writes 32-bit registers
through `vnic_reg_read()`/`vnic_reg_write()`, exactly as a real driver would talk to a PCIe NIC over
MMIO. Writing the TX tail register (`TDT`) is the doorbell: it wakes the engine kthread, which
consumes pending TX descriptors, marks them done, and raises a simulated interrupt (`ICR`/`ICS`) that
a tasklet turns into NAPI scheduling — the same top-half/bottom-half split a real interrupt-driven
NIC driver needs.

This "Level 1" design deliberately has no PCI bus, no DMA, and no QEMU device model — everything is
software, running in one kernel module. The goal is to build the entire descriptor-ring / NAPI /
completion-signalling working flow correctly before ever touching real hardware plumbing.

## Architecture

- **`struct vnic_priv`** — per-netdev private state: the fake register file, the TX/RX rings, the
  NAPI context, and the engine kthread's wait queue.
- **`struct vnic_ring`** — a TX or RX descriptor ring: a `kcalloc`'d array of `struct vn_desc`
  (address/length/status, matching a real descriptor's on-the-wire shape) plus a parallel array of
  `struct sk_buff *` for driver-side bookkeeping.
- **Engine kthread** — sleeps on a wait queue until the doorbell (a write to `TDT` or `RDT`) wakes
  it, then walks the `[TDH, TDT)` half-open range of pending TX descriptors. For each one it copies
  the frame into the next free RX slot (an internal loopback, no real wire), always swaps the
  Ethernet src+dst MAC and additionally swaps the IPv4 src+dst addresses when the frame is IPv4 -
  non-IPv4 frames (ARP, IPv6 ND, ...) still loop back, they just skip the IP-specific step - marks
  both descriptors done (the `DD` ownership bit), updates the packet/byte counters, and raises
  `VN_INT_TXDONE`/`VN_INT_RXAVAIL`/`VN_INT_RXEMPTY` via `ICS`. If the RX ring is full it stops and
  leaves the TX descriptor unfinished - backpressure that stalls the queue instead of dropping
  frames.
- **`vnic_intr_tasklet`** — the simulated MSI bottom half: reads+clears `ICR`, ANDs against the
  current `IMS` mask, and calls `napi_schedule()` only if a TX/RX-relevant cause is both set and
  unmasked. Closes `IMS` (via `IMC`) the moment NAPI is scheduled so a poll already in flight isn't
  redundantly re-woken; `vnic_poll` reopens it once there's genuinely no more work.
- **`vnic_poll` / `vnic_tx_poll` / `vnic_rx_poll`** — the NAPI poll callback drains completed TX
  descriptors (freeing the `sk_buff`, waking the queue if it had been stopped for backpressure) and
  delivers completed RX descriptors up the stack via `napi_gro_receive()`, refilling each slot with
  a fresh `sk_buff` before handing it back to the engine. Their `_drain` counterparts
  (`vnic_tx_drain`/`vnic_rx_drain`) do the same job unconditionally at close, ignoring the `DD` bit
  entirely, so nothing posted-but-incomplete is ever left unreclaimed.

The register map and descriptor layout (`include/vnic_regs.h`) are written the way a real NIC's
datasheet would define them — offsets, RO/RW/RC access rules, and a compile-time size check on
`struct vn_desc` — so the driver-side code above the register-access layer doesn't know or care that
the "device" underneath is a kthread instead of silicon.

### Diagrams

Two interactive reference diagrams, kept in sync with the code as it changes:

- **[Lock map](https://chenyuan1230.github.io/vnic-l1/lock-map.html)** — every spinlock/mutex call
  site, who takes what and under which variant, and the nesting order that has to hold everywhere.
- **[Packet flow](https://chenyuan1230.github.io/vnic-l1/packet-flow.html)** — the full device
  lifecycle (`insmod` → interface up → one packet's TX/RX round trip → interface down → `rmmod`)
  across every execution context involved.

## Status

Phased plan follows the same Level 1 breakdown as the reference project this exercise is modeled
on: Phases 1-4 build the datapath, Phases 5-7 harden and characterize it before ever touching real
PCI/DMA/QEMU plumbing (that jump, if it happens, would be a separate "Level 2" effort - out of
scope here for now).

| Phase | Scope | Status |
|---|---|---|
| 1 | Netdev registration, fake register file, open/close lifecycle | Done |
| 2 | TX descriptor ring, `ndo_start_xmit`, engine kthread, NAPI-driven TX reclaim, ring-full backpressure | Done |
| 3 | RX ring (pre-posted skbs), engine loopback (MAC/IP swap), NAPI-driven RX delivery | Done |
| 4 | Simulated MSI via `ICR`/`ICS`/`IMS`/`IMC` + tasklet, replacing the direct `napi_schedule()` shortcut | Done |
| 5 | Concurrency/edge/lifecycle hardening - register-file locking, error-path cause reporting, MTU edge cases; KASAN-adjacent acceptance pass | Done* |
| 6 | TCP/UDP functional verification (e.g. `iperf`) over the loopback path | Done |
| 7 | Stress + profiling across packet sizes, throughput/latency characterization | Done* |

\* Phase 5's acceptance pass is Stage 0 only (`slub_debug`/`page_poison` boot params - see
[`test-logs/Phase5_test.md`](test-logs/Phase5_test.md)). Stage 1 (a from-source kernel built with
KASAN + lockdep + kmemleak) is deliberately deferred, not forgotten - revisit if a future session
needs stronger evidence than Stage 0 plus manual code-trace can provide. Phase 7's pass was
intentionally conservative (short 5s runs, edge cases and packet-size sweeps, no long sustained
stress) given Phase 6 found two real crashes under sustained load - `/proc/interrupts`
distribution and `perf`/`ftrace` hot-path profiling remain undone; see
[`test-logs/Phase7_test.md`](test-logs/Phase7_test.md).

See [`test-logs/Phase1_test.md`](test-logs/Phase1_test.md),
[`test-logs/Phase2_test.md`](test-logs/Phase2_test.md),
[`test-logs/Phase3_test.md`](test-logs/Phase3_test.md),
[`test-logs/Phase4_test.md`](test-logs/Phase4_test.md),
[`test-logs/Phase5_test.md`](test-logs/Phase5_test.md),
[`test-logs/Phase6_test.md`](test-logs/Phase6_test.md) and
[`test-logs/Phase7_test.md`](test-logs/Phase7_test.md) for the test logs and bugs caught at each
phase: a heap buffer
overflow and a soft-lockup infinite loop in Phase 2; an RX skb-length bug and an RX-ring off-by-one
NULL deref in Phase 3 (both found by flood-testing past ring capacity); an uninitialized-variable bug
caught at compile time in Phase 4; a TX skb leak on close, a missing `tx_ring` lock in the engine
kthread, and a `netif_stop_queue()` vs `netif_tx_disable()` gap that could let a close race an
in-flight transmit, all found via code audit in Phase 5; a soft lockup from a spinlock held across
the engine's whole batch and a `skb_over_panic` from `skb_put()` residue on a dropped-then-reused RX
slot, both only surfaced under Phase 6's real sustained `iperf3` traffic despite the second bug
dating back to Phase 3. Phase 7 found no new bugs.

## Building and loading

```bash
cd driver
make
sudo insmod vnic-l1.ko
ip link show vnic_loop0
```

```bash
sudo ip link set vnic_loop0 up
sudo ip addr add 10.0.0.1/24 dev vnic_loop0
# vnic_loop0's peer is a non-existent address on the same subnet - pre-seed a
# static neighbour entry so the kernel doesn't wait on unanswered ARP:
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
ping -c 5 10.0.0.2   # replies now that Phase 3 loops TX frames back into RX (0% loss expected)
```

```bash
sudo ip link set vnic_loop0 down
sudo rmmod vnic-l1
```

`make DEBUG=y` builds with `-DVNIC_DEBUG`, enabling the `PDEBUG()` trace macro.

## Layout

```
driver/vnic-l1.c        driver implementation: netdev ops, TX ring, engine kthread, NAPI
include/vnic-l1.h        private structs (vnic_priv, vnic_ring) and ring-size constants
include/vnic_regs.h      register offsets, descriptor layout, bit definitions
driver/Makefile          out-of-tree kbuild Makefile
test-logs/Phase1_test.md Phase 1 test log
test-logs/Phase2_test.md Phase 2 test log
test-logs/Phase3_test.md Phase 3 test log
test-logs/Phase4_test.md Phase 4 test log
test-logs/Phase5_test.md Phase 5 test log
test-logs/Phase6_test.md Phase 6 test log
test-logs/Phase7_test.md Phase 7 test log
docs/lock-map.html       Lock Map diagram, served via GitHub Pages
docs/packet-flow.html    Packet Flow diagram, served via GitHub Pages
```

## License

GPL-2.0, see [`LICENSE`](LICENSE).
