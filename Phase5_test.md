# Phase 5 Test Log

## Background

Phase 5 goal: concurrency/edge/lifecycle hardening on top of the working datapath from Phases 1-4,
plus a KASAN-adjacent acceptance pass. No new user-visible behavior beyond the MTU fix - this is a
correctness/robustness pass on code that was already functionally complete.

- **MTU edge case** - `vnic_change_mtu()` was previously a no-op stub. It now rejects changes while
  the interface is up (`-EBUSY`, since live buffer resize is out of scope) and correctly re-syncs
  `priv->rx_buf_size` when the interface is down, closing a heap-overflow risk where posted RX
  buffers could stay sized for a stale MTU.
- **Register-file locking** - `priv->lock` protects `ICR`/`ICS`/`IMS`/`IMC` (`spin_lock_irqsave`,
  per-branch). A new `tx_ring->lock` was added to `vnic_engine_run()`, nested outside
  `rx_ring->lock`, with `TDH`/`TDT` reads moved inside the lock (a stale pre-lock read would
  otherwise still be usable after the lock closes around the loop body). Full lock-ordering audit
  traced every `spin_lock`/`spin_unlock` site in the file: the established order is
  `tx_ring->lock` &sup; `rx_ring->lock` &sup; `priv->lock`, consistently followed, no reversals, no
  bh/context mismatches.
- **`vnic_tx_drain()`** (new) - `vnic_release()` only ever drained the RX ring; any TX skb that
  completed in the narrow window between the tasklet being disabled and it actually running was
  never reclaimed anywhere, not even at `rmmod`'s `vnic_ring_free()` (which only frees the pointer
  array, not the individual skbs) - a real, if narrow, leak. `vnic_tx_drain()` mirrors
  `vnic_rx_drain()`: unconditional sweep, `dev_kfree_skb()`, direct TDH/TDT reset (no doorbell).
- **Naming** - `vnic_rx()` -> `vnic_rx_poll()`, `vnic_tx_clean()` -> `vnic_tx_poll()`, so the
  NAPI-driven partial pass (`_poll`) is no longer indistinguishable by name from the unconditional
  close-time sweep (`_drain`).
- **`WRITE_ONCE` consistency** - `vnic_rx_poll()` now clears `desc[ntc].status` immediately when
  nulling `bufs[ntc]`, instead of relying on the refill loop to catch up later (closes a
  stale-DD-bit gap on the OOM path). `vnic_rx_drain()`'s status clear is now `WRITE_ONCE`, matching
  every other site that touches this field.
- **`VN_INT_ERR`** - considered wiring up a second trigger site (`vnic_tx()`'s `skb_linearize()`
  failure), then reverted the existing one instead. The tasklet's own condition
  (`cause & mask & ~VN_INT_ERR`) means ERR alone is read and silently discarded - no consumer
  exists. Confirmed the reference project's Level 1 *and* Level 2 never raise it either; it stays
  defined and included in the `IMS`/`IMC` mask-everything lines for symmetry, but unused - it
  represents genuine async device-side faults, which only exist once there's a real Level 2 device
  the driver can't synchronously introspect.
- **`vnic_init_module()`** - fixed a comment/code mismatch: the `RDT` init write claimed to bypass
  `vnic_reg_write()` (avoiding the doorbell) but actually called it. Harmless today only because
  `RDH`/`RDT`/`TDH`/`TDT` are all still 0 at that point (empty-ring no-op), not because the code was
  correct.
- **`netif_tx_disable()` + `run_lock` quiesce** - `vnic_release()` used `netif_stop_queue()`, which
  only marks the queue stopped and does not wait out an `vnic_tx()` call already in flight; the
  reference project's `ndo_stop` path uses `netif_tx_disable()` specifically for that reason
  (confirmed by reading it). Switched to `netif_tx_disable()`, and added a `struct mutex run_lock`
  that the engine kthread holds for the duration of each `vnic_engine_run()` pass. `vnic_release()`
  now does a lock+unlock quiesce on `run_lock` right after `napi_disable()`/`tasklet_disable()` -
  placed there (not earlier, unlike the reference's `CTRL.TXEN`-gated version) because by that point
  nothing can ring `TDT`/`RDT` again, so waiting out a currently-in-progress run is sufficient
  without needing a separate enable flag. This closes the Phase 5 lock map's previously-open item
  ("`vnic_tx()` not RTNL-serialized").
- **Stage 0 KASAN-adjacent gate** - `slub_debug=FZPU page_poison=1` added to the guest's boot
  cmdline (`/etc/default/grub.d/50-cloudimg-settings.cfg`, not `/etc/default/grub` - the cloud-image
  drop-in is sourced second and silently wins). Confirmed via `/proc/cmdline` and
  `SLAB_POISON`/`SLUB` lines in `dmesg` after reboot. Stage 1 (a from-source KASAN + lockdep +
  kmemleak kernel) deliberately deferred.

## Environment setup before testing

Same as prior phases - static neighbour entry required every fresh `insmod`:
```bash
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
```
This run additionally requires the guest already booted with `slub_debug=FZPU page_poison=1` on the
cmdline (`cat /proc/cmdline` to confirm) - see Background above for how that's wired up.

## Test Steps

### 1. Build

```bash
cd ~/vnic-l1/driver
make clean && make DEBUG=y
```

Result: zero warnings.

### 2. Load, confirm engine kthread alive

```bash
sudo dmesg -C && sudo insmod vnic-l1.ko && sudo dmesg | tail -10
ip link show vnic_loop0
ps -eLf | grep vnic-l1-engine
```

Result: loads cleanly, `[vnic-l1-engine]` kthread alive.

### 3. Baseline ping under `slub_debug`

```bash
sudo ip link set vnic_loop0 up
sudo ip addr add 10.0.0.1/24 dev vnic_loop0
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
ping -c 10 -i 0.2 -W 1 10.0.0.2
sudo dmesg | grep -iE "oops|bug:|warning|panic|lockup|redzone|poison|corrupt"
```

Result: `10 packets transmitted, 10 received, 0% packet loss`. No slab violations - the new
`tx_ring->lock` nesting in `vnic_engine_run()` and the `priv->lock`-guarded register accesses don't
trip any redzone/poison/UAF check under normal traffic.

PASSED.

### 4. MTU edge case - `-EBUSY` while up, success while down, verified at the new MTU

```bash
sudo ip link set vnic_loop0 mtu 9000          # while up
echo "exit code: $?"
sudo ip link set vnic_loop0 down
sudo ip link set vnic_loop0 mtu 9000          # while down
echo "exit code: $?"
sudo ip link set vnic_loop0 up
sudo ip addr add 10.0.0.1/24 dev vnic_loop0
sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
ping -c 5 -s 8900 -W 1 10.0.0.2
sudo dmesg | grep -iE "oops|bug:|warning|panic|redzone|poison|corrupt"
```

Result:

```
RTNETLINK answers: Device or resource busy
exit code: 2
...
exit code: 0
29: vnic_loop0: ... mtu 9000 ...
--- 10.0.0.2 ping statistics ---
5 packets transmitted, 5 received, 0% packet loss, time 4107ms
(no oops/bug/warning/panic/redzone/poison/corrupt matches)
```

PASSED - `-EBUSY` correctly rejected the change while up; the change succeeded while down;
`rx_buf_size` correctly followed the new MTU (8942-byte frames delivered with zero slab corruption -
under the old no-op `vnic_change_mtu()`, this would have overflowed a buffer still sized for 1500).

### 5. Flood test - 5000 packets through the new lock structure

```bash
sudo ping -f -c 5000 -W 1 10.0.0.2
sudo dmesg | grep -iE "oops|bug:|warning|panic|lockup|redzone|poison|corrupt"
ip -s link show vnic_loop0
```

Result: `5000 packets transmitted, 5000 received, 0% packet loss, time 406ms`, no violations.

PASSED - stresses the `tx_ring->lock`/`rx_ring->lock` nesting in `vnic_engine_run()` at high rate;
no lock-order deadlock, no corruption.

### 6. `rmmod` with traffic in flight - the leak-fix regression test

```bash
ping -c 30 -i 0.02 -W 1 10.0.0.2 >/dev/null 2>&1 &
sudo rmmod vnic-l1
sudo dmesg | grep -iE "oops|bug:|warning|panic|lockup|redzone|poison|corrupt"
```

Result:

```
[...] vnic: vnic_cleanup: unloading
[...] vnic: vnic_release: closing, draining rx ring
[...] vnic: vnic_tx_drain: freed 0 tx buffers
[...] vnic: vnic_rx_drain: freed 255 rx buffers
```

PASSED - clean unload while traffic was mid-flight, `vnic_tx_drain()` runs unconditionally as part
of teardown (0 in this run - `vnic_tx_poll()` had already reclaimed everything by the time drain got
the lock; repeated attempts to force a nonzero count via unpaced `raw_flood.py` bursts right up to
`rmmod` did not reproduce a nonzero count either - the actual race window (tasklet disabled before
it gets to run for the last completion) is real by code inspection but too narrow to hit reliably
via black-box timing in this environment. This is exactly the class of bug Stage 1's kmemleak is for,
not manual timing races - see Background.

### 7. Repeated load/unload x5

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
sudo dmesg | grep -iE "oops|bug:|warning|panic|lockup|redzone|poison|corrupt"
ps -eLf | grep vnic-l1-engine
```

Result: rounds 2, 3, 4 - `10/10, 0% packet loss` (round 3 shows a 706ms RTT outlier, no loss). Round
1 - `9/10, 10% packet loss`; round 5 - `10/10, 0% packet loss` but a 1046ms RTT outlier. No
oops/warning/redzone/poison/corrupt in any round. For round 1's loss specifically: sliced `dmesg` to
just that round's window and counted 19 `vnic_rx_poll: delivered` lines (matching 9 completed
request+reply round trips under the doubled-count convention, consistent with "9 received") with no
anomaly anywhere in the log - every TX/RX pair processed normally, no stall, no ring-full backpressure,
no error path hit. Combined with round 5's RTT spike crossing the same ~1s territory as round 1's
missed reply, this matches the host-scheduler-jitter pattern already documented in Phase3/4_test.md
(a reply lands just past `ping`'s `-W 1` cutoff) rather than a functional regression - the driver's
own bookkeeping shows nothing wrong in either round.

No leftover `[vnic-l1-engine]` kthread after the final round. CPU idle afterward (95.5% id, no core
pegged).

PASSED (with the above jitter note, consistent with prior phases).

### 8. Static lock-ordering audit

Not a runtime test - traced every `spin_lock`/`spin_unlock` call site in `vnic-l1.c` by hand (see
[Phase 5 lock map](https://claude.ai/code/artifact/30979171-55c4-406a-8a84-894cca4f2f18) for the
visual reference built partway through this phase, predating the `tx_ring->lock` addition - the
table above in Background reflects the final state after that addition).

Result: consistent total order `tx_ring->lock` &sup; `rx_ring->lock` &sup; `priv->lock` everywhere;
`priv->lock` is always a leaf (never held while acquiring another lock); no `spin_lock`/`spin_lock_bh`
mismatch relative to calling context (the two plain `spin_lock()` sites - `vnic_tx_poll()`,
`vnic_rx_poll()` - are only ever reached from `vnic_poll()`, always softirq context).

PASSED - no ordering violation found.

### 9. `netif_tx_disable()` + `run_lock` quiesce - teardown timing, no deadlock

```bash
# clean baseline
ping -c 10 -i 0.2 -W 1 10.0.0.2
sudo dmesg | grep -iE "oops|bug:|warning|panic|lockup|redzone|poison|corrupt"

# traffic in flight, timed teardown, wrapped in timeout to catch a hang
ping -c 30 -i 0.02 -W 1 10.0.0.2 >/dev/null 2>&1 &
start=$(date +%s%N)
timeout 15 sudo ip link set vnic_loop0 down
mid=$(date +%s%N)
timeout 15 sudo rmmod vnic-l1
end=$(date +%s%N)
echo "down took: $(( (mid-start)/1000000 )) ms"
echo "rmmod took: $(( (end-mid)/1000000 )) ms"

# 5x repeated cycle, each teardown timed and timeout-wrapped
for i in 1 2 3 4 5; do
  sudo insmod vnic-l1.ko
  sudo ip link set vnic_loop0 up
  sudo ip addr add 10.0.0.1/24 dev vnic_loop0
  sudo ip neigh replace 10.0.0.2 lladdr 02:00:00:00:00:02 dev vnic_loop0 nud permanent
  ping -c 10 -W 1 10.0.0.2
  start=$(date +%s%N)
  timeout 10 sudo ip link set vnic_loop0 down
  timeout 10 sudo rmmod vnic-l1
  end=$(date +%s%N)
  echo "round $i teardown: $(( (end-start)/1000000 )) ms"
done
```

Result:

```
10 packets transmitted, 10 received, 0% packet loss
(no oops/bug/warning/panic/lockup/deadlock/redzone/poison/corrupt matches)

down took: 15 ms
rmmod took: 40 ms
vnic: vnic_release: closing, draining rx ring
vnic: vnic_tx_drain: freed 0 tx buffers
vnic: vnic_rx_drain: freed 255 rx buffers
vnic: vnic_cleanup: unloading

round 1 teardown: 71 ms   (9/10 - jitter, see step 7's note; not a hang)
round 2 teardown: 59 ms   (10/10, 0% loss)
round 3 teardown: 47 ms   (10/10, 0% loss)
round 4 teardown: 53 ms   (10/10, 0% loss)
round 5 teardown: 53 ms   (10/10, 0% loss, 1024ms RTT outlier - same jitter pattern)
```

PASSED - every `down`/`rmmod` completed in well under the `timeout` wrapper (15s / 10s), no hang, no
deadlock, no leftover `[vnic-l1-engine]` kthread after the final round. `netif_tx_disable()` waiting
out an in-flight `vnic_tx()` and the `run_lock` quiesce waiting out an in-progress
`vnic_engine_run()` both add negligible teardown latency (tens of ms, dominated by the RX ring drain
logging, not the new synchronization). Confirms no mutex misuse (a bad nesting order would hang, not
corrupt silently) - this closes the lock map's previously-open "`vnic_tx()` not RTNL-serialized"
item.

## Conclusion

All 9 items pass. `slub_debug`/`page_poison` stayed clean across every step, including the new
`tx_ring->lock` nesting, the MTU resize path, and the new `run_lock` quiesce. The one known gap is
empirical, not logical: the `vnic_tx_drain()` leak fix could not be forced to a nonzero count via
black-box timing despite repeated attempts - the fix is correct by code trace (traced in the driving
conversation, not repeated here), but proving it empirically needs Stage 1's kmemleak, not manual
races.

Remaining Phase 5 items, deliberately not done this session:
- Stage 1 (from-source KASAN + lockdep + kmemleak kernel) - deferred by choice, revisit if a future
  session needs stronger evidence than Stage 0 + code-trace can provide.

Ready to move on to Phase 6 (TCP/UDP functional verification) once this is committed.
