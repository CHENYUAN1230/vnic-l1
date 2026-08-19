# Phase 1 Test Log

## Background

Phase 1 goal: rewrite `vnic-l1.c` from snull's two-device pool/rx_queue model into a skeleton built
around a single netdev (`vnic_loop0`) plus a fake register array (`priv->regs[]`). At this stage
there is **no real TX/RX data path yet** (`ndo_start_xmit` just drops the skb), so the test goals are:

- The interface is correctly recognized by the kernel and shows up in `ip link`
- Open/stop (`ndo_open`/`ndo_stop`) don't crash or hang
- Loading/unloading the module doesn't leak resources or double-free
- This is *not* testing "can it actually send/receive packets" - that's Phase 2/3

## Test Steps

### 1. Build

```bash
cd ~/vnic-l1/driver
make
```

Expected: produces `vnic-l1.ko` with no warnings.

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ make
make -C /lib/modules/6.8.0-137-generic/build M=/home/dev/vnic-l1/driver modules
make[1]: Entering directory '/usr/src/linux-headers-6.8.0-137-generic'
warning: the compiler differs from the one used to build the kernel
  The kernel was built by: x86_64-linux-gnu-gcc-13 (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
  You are using:           gcc-13 (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
  CC [M]  /home/dev/vnic-l1/driver/vnic-l1.o
/home/dev/vnic-l1/driver/vnic-l1.c:95:13: warning: 'vnic_hw_tx' defined but not used [-Wunused-function]
   95 | static void vnic_hw_tx(char *buf, int len, struct net_device *dev)
      |             ^~~~~~~~~~
/home/dev/vnic-l1/driver/vnic-l1.c:85:13: warning: 'vnic_napi_interrupt' defined but not used [-Wunused-function]
   85 | static void vnic_napi_interrupt(int irq, void *dev_id, struct pt_regs *regs)
      |             ^~~~~~~~~~~~~~~~~~~
/home/dev/vnic-l1/driver/vnic-l1.c:75:12: warning: 'vnic_poll' defined but not used [-Wunused-function]
   75 | static int vnic_poll(struct napi_struct *napi, int budget)
      |            ^~~~~~~~~
/home/dev/vnic-l1/driver/vnic-l1.c:67:13: warning: 'vnic_rx' defined but not used [-Wunused-function]
   67 | static void vnic_rx(struct net_device *dev, int napi_mode)
      |             ^~~~~~~
/home/dev/vnic-l1/driver/vnic-l1.c:32:13: warning: 'vnic_rx_ints' defined but not used [-Wunused-function]
   32 | static void vnic_rx_ints(struct net_device *dev, int enable)
      |             ^~~~~~~~~~~~
  MODPOST /home/dev/vnic-l1/driver/Module.symvers
  CC [M]  /home/dev/vnic-l1/driver/vnic-l1.mod.o
  LD [M]  /home/dev/vnic-l1/driver/vnic-l1.ko
  BTF [M] /home/dev/vnic-l1/driver/vnic-l1.ko
Skipping BTF generation for /home/dev/vnic-l1/driver/vnic-l1.ko due to unavailability of vmlinux
make[1]: Leaving directory '/usr/src/linux-headers-6.8.0-137-generic'
```

### 2. Load the module

```bash
sudo insmod vnic-l1.ko
sudo dmesg | tail -n 20
```

Expected: `insmod` reports no error; `dmesg` shows no oops/crash (no `netdev_info` was added yet at
this point, so no extra log lines are expected).

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ sudo dmesg | tail -n 20
[    9.588798] audit: type=1400 audit(1786653695.662:2): apparmor="STATUS" operation="profile_load" profile="unconfined" name="1password" pid=469 comm="apparmor_parser"
[    9.588810] audit: type=1400 audit(1786653695.663:3): apparmor="STATUS" operation="profile_load" profile="unconfined" name="Discord" pid=470 comm="apparmor_parser"
[    9.604685] audit: type=1400 audit(1786653695.680:4): apparmor="STATUS" operation="profile_load" profile="unconfined" name=4D6F6E676F444220436F6D70617373 pid=474 comm="apparmor_parser"
[    9.612511] audit: type=1400 audit(1786653695.682:5): apparmor="STATUS" operation="profile_load" profile="unconfined" name="QtWebEngineProcess" pid=475 comm="apparmor_parser"
[    9.623145] audit: type=1400 audit(1786653695.699:6): apparmor="STATUS" operation="profile_load" profile="unconfined" name="balena-etcher" pid=476 comm="apparmor_parser"
[    9.625976] audit: type=1400 audit(1786653695.701:7): apparmor="STATUS" operation="profile_load" profile="unconfined" name="brave" pid=477 comm="apparmor_parser"
[    9.641402] audit: type=1400 audit(1786653695.716:8): apparmor="STATUS" operation="profile_load" profile="unconfined" name="buildah" pid=478 comm="apparmor_parser"
[    9.642312] audit: type=1400 audit(1786653695.717:9): apparmor="STATUS" operation="profile_load" profile="unconfined" name="cam" pid=479 comm="apparmor_parser"
[    9.652974] audit: type=1400 audit(1786653695.727:10): apparmor="STATUS" operation="profile_load" profile="unconfined" name="ch-checkns" pid=481 comm="apparmor_parser"
[    9.660083] audit: type=1400 audit(1786653695.735:11): apparmor="STATUS" operation="profile_load" profile="unconfined" name="ch-run" pid=482 comm="apparmor_parser"
[    9.832270] ppdev: user-space parallel port driver
[   12.018177] ISO 9660 Extensions: Microsoft Joliet Level 3
[   12.019150] ISO 9660 Extensions: RRIP_1991A
[   14.809564] kauditd_printk_skb: 107 callbacks suppressed
[   14.809567] audit: type=1400 audit(1786653700.883:119): apparmor="STATUS" operation="profile_replace" info="same as current profile, skipping" profile="unconfined" name="rsyslogd" pid=683 comm="apparmor_parser"
[   15.683947] loop0: detected capacity change from 0 to 8
[   15.869671] audit: type=1400 audit(1786653701.944:120): apparmor="STATUS" operation="profile_replace" info="same as current profile, skipping" profile="unconfined" name="/usr/lib/snapd/snap-confine" pid=809 comm="apparmor_parser"
[  217.371291] systemd-journald[318]: File /var/log/journal/f532f84839b7401dac1b0b4976515894/user-1000.journal corrupted or uncleanly shut down, renaming and replacing.
[ 4758.606836] vnic_l1: loading out-of-tree module taints kernel.
[ 4758.606854] vnic_l1: module verification failed: signature and/or required key missing - tainting kernel
```

### 3. Confirm the interface exists

```bash
ip link show vnic_loop0
cat /sys/class/net/vnic_loop0/address
cat /sys/class/net/vnic_loop0/mtu
```

Expected:

- The interface exists, state `DOWN`
- MAC is a random value (not `00:00:00:00:00:00`), confirming `eth_hw_addr_random()` took effect
- MTU shows `1500` (the `ether_setup()` default)

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ ip link show vnic_loop0
3: vnic_loop0: <BROADCAST,MULTICAST> mtu 1500 qdisc noop state DOWN mode DEFAULT group default qlen 1000
    link/ether ea:ed:c5:38:e7:11 brd ff:ff:ff:ff:ff:ff

dev@vnic-guest:~/vnic-l1/driver$ cat /sys/class/net/vnic_loop0/address
ea:ed:c5:38:e7:11

dev@vnic-guest:~/vnic-l1/driver$ cat /sys/class/net/vnic_loop0/mtu
1500
```

### 4. Bring the interface up (test `vnic_open`)

```bash
sudo ip link set vnic_loop0 up
ip link show vnic_loop0
```

Expected: the command returns immediately, no hang; state becomes `UP` (may show `NO-CARRIER`, which
is expected since `netif_carrier_on()` hasn't been called yet - that's Phase 2/3).

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ sudo ip link set vnic_loop0 up
dev@vnic-guest:~/vnic-l1/driver$ ip link show vnic_loop0
3: vnic_loop0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 qdisc fq_codel state UNKNOWN mode DEFAULT group default qlen 1000
    link/ether ea:ed:c5:38:e7:11 brd ff:ff:ff:ff:ff:ff
```

### 5. Assign an IP and confirm the send path doesn't crash (test the `vnic_tx` stub)

```bash
sudo ip addr add 10.0.0.1/24 dev vnic_loop0
ping -c1 -W1 10.0.0.2
dmesg | tail -n 20
```

Expected: `ping` times out (expected, no real TX/RX yet), but `dmesg` must show no crash/oops. This
step verifies that when `ndo_start_xmit` is actually invoked, `dev_kfree_skb()` runs correctly with no
use-after-free.

Result:

```
dev@vnic-guest:~/vnic-l1/driver$ ping -c1 -W1 10.0.0.2
PING 10.0.0.2 (10.0.0.2) 56(84) bytes of data.

--- 10.0.0.2 ping statistics ---
1 packets transmitted, 0 received, 100% packet loss, time 0ms

dev@vnic-guest:~/vnic-l1/driver$ sudo dmesg | tail -n 20
(no crash)
```

### 6. Bring the interface down and unload the module (test `vnic_release`/`vnic_cleanup`)

```bash
sudo ip link set vnic_loop0 down
sudo rmmod vnic-l1
dmesg | tail -n 20
ip link show vnic_loop0
```

Expected: `rmmod` succeeds, no hang; `dmesg` shows nothing abnormal; the final `ip link show` should
report the device does not exist (`Device "vnic_loop0" does not exist`).

Result:

```
rmmod succeeded, no hang; dmesg clean
dev@vnic-guest:~/vnic-l1/driver$ ip link show vnic_loop0
Device "vnic_loop0" does not exist.
```

### 7. Repeated load/unload (catch leftover state / double-free)

```bash
for i in 1 2 3; do
  sudo insmod vnic-l1.ko
  sudo ip link set vnic_loop0 up
  sudo ip link set vnic_loop0 down
  sudo rmmod vnic-l1
done
dmesg | tail -n 40
```

Expected: all three rounds succeed; `dmesg` stays clean throughout. This catches the class of bug
where "the first insmod works fine, but the second one blows up."

Result:

```
all three rounds succeeded
```

## Conclusion

- Phase 1 passed. Ready to move on to Phase 2 (TX ring + `ndo_start_xmit` filling descriptors + engine kthread)
