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
consumes pending TX descriptors, marks them done, and schedules NAPI to reclaim them.

This "Level 1" design deliberately has no PCI bus, no DMA, and no QEMU device model — everything is
software, running in one kernel module. The goal is to build the entire descriptor-ring / NAPI /
completion-signalling working flow correctly before ever touching real hardware plumbing.

## Architecture

- **`struct vnic_priv`** — per-netdev private state: the fake register file, the TX/RX rings, the
  NAPI context, and the engine kthread's wait queue.
- **`struct vnic_ring`** — a TX or RX descriptor ring: a `kcalloc`'d array of `struct vn_desc`
  (address/length/status, matching a real descriptor's on-the-wire shape) plus a parallel array of
  `struct sk_buff *` for driver-side bookkeeping.
- **Engine kthread** — sleeps on a wait queue until the doorbell wakes it, then walks the
  `[TDH, TDT)` half-open range of pending TX descriptors, marks each one done (the `DD` ownership
  bit), updates the packet/byte counters, and calls `napi_schedule()`.
- **`vnic_poll` / `vnic_tx_clean`** — the NAPI poll callback drains completed TX descriptors, frees
  the associated `sk_buff`, and wakes the queue if it had been stopped for backpressure.

The register map and descriptor layout (`include/vnic_regs.h`) are written the way a real NIC's
datasheet would define them — offsets, RO/RW/RC access rules, and a compile-time size check on
`struct vn_desc` — so the driver-side code above the register-access layer doesn't know or care that
the "device" underneath is a kthread instead of silicon.

## Status

| Phase | Scope | Status |
|---|---|---|
| 1 | Netdev registration, fake register file, open/close lifecycle | Done |
| 2 | TX descriptor ring, `ndo_start_xmit`, engine kthread, NAPI-driven TX reclaim, ring-full backpressure | Done |
| 3 | RX ring (pre-posted skbs), engine loopback (MAC/IP swap), NAPI-driven RX delivery | Planned |
| 4 | Simulated MSI via `ICR`/`ICS`/`IMS`/`IMC` + tasklet, replacing the direct `napi_schedule()` shortcut | Planned |

See [`Phase1_test.md`](Phase1_test.md) and [`Phase2_test.md`](Phase2_test.md) for the test logs and
bugs caught at each phase (a heap buffer overflow and a soft-lockup infinite loop, both found by
flood-testing the TX ring past its capacity).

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
ping -c 5 10.0.0.2   # times out until Phase 3 adds RX loopback - TX still exercises the full path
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
Phase1_test.md           Phase 1 test log
Phase2_test.md           Phase 2 test log
```

## License

GPL-2.0, see [`LICENSE`](LICENSE).
