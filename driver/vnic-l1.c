

#include <linux/module.h>
#include <linux/init.h>
#include <linux/moduleparam.h>

#include <linux/sched.h>
#include <linux/kernel.h> /* printk() */
#include <linux/slab.h> /* kmalloc() */
#include <linux/errno.h>  /* error codes */
#include <linux/types.h>  /* size_t */
#include <linux/interrupt.h> /* mark_bh */

#include <linux/in.h>
#include <linux/netdevice.h>   /* struct device, and other headers */
#include <linux/etherdevice.h> /* eth_type_trans */
#include <linux/ip.h>          /* struct iphdr */
#include <linux/tcp.h>         /* struct tcphdr */
#include <linux/skbuff.h>
#include <linux/version.h> 	/* LINUX_VERSION_CODE  */

#include "vnic-l1.h"

#include <linux/in6.h>
#include <asm/checksum.h>

MODULE_AUTHOR("Yu An Chen");
MODULE_LICENSE("Dual BSD/GPL"); 

/*
 * write and read regster helper function
 */
static void vnic_reg_write(struct vnic_priv *priv, u32 off, u32 val)
{
	priv->regs[off / 4] = val;
	if(off == VN_REG_TDT){
		priv->doorbell = true;
		wake_up_interruptible(&priv->wq);
	}
}

static inline u32 vnic_reg_read(struct vnic_priv *priv, u32 off)
{
	return priv->regs[off / 4];
}


/*
 * ring allocate and release
 */

static void vnic_ring_free(struct vnic_ring *ring)
{

	/* free ring->desc */
	if(ring->desc){
		kfree(ring->desc);
		ring->desc = NULL;
	}

	/* free ring->bufs */
	if(ring->bufs){
		kfree(ring->bufs);
		ring->bufs = NULL;
	}
	return;
}
static int vnic_ring_alloc(struct vnic_ring *ring, u32 count) // count * VN_DESC_SIZE goes into VN_REG_TDLEN
{
	int err = 0;
	/* allocate ring->desc */
	ring->desc = kcalloc(count, sizeof(struct vn_desc), GFP_KERNEL); // use kcalloc for initial to 0
	if(!ring->desc){
		printk(KERN_NOTICE "Ran out of memory allocating ring>desc\n");
		err = -ENOMEM;
		goto rollback;
	}

	/* allocate ring->bufs */
	ring->bufs = kcalloc(count, sizeof(struct sk_buff*), GFP_KERNEL);
	if(!ring->bufs){
		printk(KERN_NOTICE "Ran out of memory allocating ring->bufs\n");
		err = -ENOMEM;
		goto rollback;
	}

	/* initial others */
	ring->count = count;
	ring->next_to_use = 0;
	ring->next_to_clean = 0;
	spin_lock_init(&ring->lock);
	return 0;

rollback:
	vnic_ring_free(ring);
	return err;

}



    
/*
 * Open and close
 */

static int vnic_open(struct net_device *dev)
{	
	struct vnic_priv *priv = netdev_priv(dev);
	napi_enable(&priv->napi);
	netif_start_queue(dev);

	return 0;
}

static int vnic_release(struct net_device *dev)
{

	netif_stop_queue(dev); /* can't transmit any more */
	struct vnic_priv *priv = netdev_priv(dev);
	napi_disable(&priv->napi);
	
	return 0;
}

/*
 * clean tx ring
 */
static void vnic_tx_clean(struct vnic_priv *priv, int budget)
{
	struct vnic_ring *tx_ring = &priv->tx_ring;
	while(tx_ring->next_to_clean != tx_ring->next_to_use){
		if(tx_ring->desc[tx_ring->next_to_clean].status & VN_DESC_DD){
			napi_consume_skb(tx_ring->bufs[tx_ring->next_to_clean], budget);
			tx_ring->bufs[tx_ring->next_to_clean] = NULL;
			tx_ring->desc[tx_ring->next_to_clean].status = 0;
			// tx_ring->desc[tx_ring->next_to_clean] = NULL; // ?
			tx_ring->next_to_clean = (tx_ring->next_to_clean + 1) % tx_ring->count;
		}
		else
			break;
	}
	if (netif_queue_stopped(priv->dev) && (tx_ring->next_to_use + 1) % tx_ring->count != tx_ring->next_to_clean)
		netif_wake_queue(priv->dev);

}


/*
 * Receive a packet: retrieve, encapsulate and pass over to upper levels
 *
 * napi_mode: 0 = netif_rx, 1 = netif_receive_skb
 */
static void vnic_rx(struct net_device *dev, int napi_mode)
{
	return;
}

/*
 * The poll implementation.
 */
static int vnic_poll(struct napi_struct *napi, int budget)
{
	struct vnic_priv *priv = container_of(napi, struct vnic_priv, napi);
	vnic_tx_clean(priv, budget);
	napi_complete_done(napi, 0);
	return 0;
}
	    



/*
 * pretend to be driver
 * Engine kthread (triggered by kthread_run() in vnic_init_module())
 */

static void vnic_engine_run(struct vnic_priv *priv)
{
	struct vnic_ring *tx_ring = &priv->tx_ring;
	u32 th = vnic_reg_read(priv, VN_REG_TDH); // tx ring header
	u32 tt = vnic_reg_read(priv, VN_REG_TDT); // tx ring tail
	u32 txp = vnic_reg_read(priv, VN_REG_STAT_TXPKTS); // packets transmitted
	u32 txb = vnic_reg_read(priv, VN_REG_STAT_TXBYTES); // bytes transmitted

	while(th != tt){
		tx_ring->desc[th].status |= VN_DESC_DD; // set as  1 = driver-owned
		txp ++;
		txb += tx_ring->desc[th].len;
		th = (th + 1) % tx_ring->count;
	}
	vnic_reg_write(priv, VN_REG_TDH, th);
	vnic_reg_write(priv, VN_REG_STAT_TXPKTS, txp); 
	vnic_reg_write(priv, VN_REG_STAT_TXBYTES, txb);
	napi_schedule(&priv->napi); // napi_schedule() checks napi_schedule_prep() internally before scheduling; the raw __napi_schedule() skips that check and must not be called directly here
}

static int vnic_engine_thread(void *data)
{
	/*
	 * kthread_should_stop() == true when vnic_cleanup() call kthread_stop()
	 *
	 */
	struct vnic_priv *priv = data;
	while(!kthread_should_stop()){ 
		wait_event_interruptible(priv->wq, priv->doorbell || kthread_should_stop()); // kthread sleeps here while (priv->doorbell || kthread_should_stop()) is false
		priv->doorbell = false;
		if(kthread_should_stop())
			break;
		vnic_engine_run(priv);  // do real thing
	}
	return 0;
}



/*
 * Transmit a packet (called by the kernel: ndo_start_xmit)
 */
static int vnic_tx(struct sk_buff *skb, struct net_device *dev)
{
	int ret = 0;
	
	struct vnic_priv *priv = netdev_priv(dev);
	struct vnic_ring *tx_ring = &priv->tx_ring;
	struct vn_desc *des = tx_ring->desc;
	struct sk_buff **buf = tx_ring->bufs;
	

	
	spin_lock_bh(&tx_ring->lock); // process context vs. softirq context - spin_lock_bh() disables the local CPU's bottom half so neither can run concurrently
	if((tx_ring->next_to_use + 1) % tx_ring->count == tx_ring->next_to_clean){ // save one spot to recognize full vs. empty
		netif_stop_queue(dev);
		ret = NETDEV_TX_BUSY;
		goto out;
	}

	/*
	 * check whether the skb is fragmented
	 */
	if (skb_linearize(skb)) {
		dev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);   // once we own this skb we must dispose of it, even on failure
		ret = NETDEV_TX_OK;   // the skb has already been consumed (dropped)
		goto out;
	}

	/* tx_ring->desc point to skb data */
	/* cast through unsigned long (guaranteed pointer-width) before narrowing/widening to the u64 stored in desc->addr */
	des[tx_ring->next_to_use].addr = (u64)(unsigned long)skb->data;
	des[tx_ring->next_to_use].len = skb->len;
	des[tx_ring->next_to_use].status = 0; // DD bit = 0, device-owned(cpu)

	/* tx_ring->bufs point to skb */
	buf[tx_ring->next_to_use] = skb;

	tx_ring->next_to_use = (tx_ring->next_to_use + 1) % tx_ring->count;
	vnic_reg_write(priv, VN_REG_TDT, tx_ring->next_to_use); // [TDH, next_to_use) is a half-open range, like C++ end() - it points one past the last valid element

out:
	spin_unlock_bh(&tx_ring->lock);
	return ret; 
}



/*
 * Return statistics to the caller
 */
static void vnic_get_stats64(struct net_device *dev, struct rtnl_link_stats64 *stats)
{
	struct vnic_priv *priv = netdev_priv(dev);
	// Total received and transmitted packets.
	stats->rx_packets = vnic_reg_read(priv, VN_REG_STAT_RXPKTS);
	stats->tx_packets = vnic_reg_read(priv, VN_REG_STAT_TXPKTS);
	stats->rx_bytes   = vnic_reg_read(priv, VN_REG_STAT_RXBYTES); 
	stats->tx_bytes   = vnic_reg_read(priv, VN_REG_STAT_TXBYTES);
	stats->rx_dropped   = vnic_reg_read(priv, VN_REG_STAT_RXDROP);
	stats->tx_dropped   = vnic_reg_read(priv, VN_REG_STAT_TXDROP) + dev->stats.tx_dropped;
	// driver-side drop (rejected before ever reaching the device, e.g. skb_linearize() failure) +
	// device-side drop (the device received the descriptor but decided it could not process it)
}






/*
 * The "change_mtu" method is usually not needed.
 * If you need it, it must be like this.
 */
static int vnic_change_mtu(struct net_device *dev, int new_mtu)
{
	return 0; /* success */
}


static const struct net_device_ops vnic_netdev_ops = {
	.ndo_open            = vnic_open,
	.ndo_stop            = vnic_release,
	.ndo_start_xmit      = vnic_tx,
	.ndo_get_stats64     = vnic_get_stats64,
	.ndo_change_mtu      = vnic_change_mtu,
};



/*
 * The devices
 */

struct net_device *netdev; // only one device



/*
 * Finally, the module stuff
 */

static void vnic_cleanup(void)
{
	if (netdev) {
		unregister_netdev(netdev);

		struct vnic_priv *priv = netdev_priv(netdev);
		if(priv->engine)
			kthread_stop(priv->engine);
		vnic_ring_free(&priv->rx_ring);
		vnic_ring_free(&priv->tx_ring);
		free_netdev(netdev); //will call netif_napi_del()
		netdev = NULL;
	}
	return;
}




static int vnic_init_module(void)
{
	int ret = 0;
	struct vnic_priv *priv;

	netdev = alloc_etherdev(sizeof(struct vnic_priv));
	if(!netdev){
		ret = -ENOMEM;
		return ret;
	}

	strscpy(netdev->name, "vnic_loop%d", sizeof(netdev->name));
	netdev->netdev_ops = &vnic_netdev_ops;
	eth_hw_addr_random(netdev);     // let the kernel assign a random MAC
	netdev->min_mtu = VN_MTU_MIN;
	netdev->max_mtu = VN_MTU_MAX;

	priv = netdev_priv(netdev);
	priv->dev = netdev;
	netif_napi_add(netdev, &priv->napi, vnic_poll);
	spin_lock_init(&priv->lock);
	/* fill regs[] */
	priv->regs[VN_REG_ID/4] = VN_ID_MAGIC;
	priv->regs[VN_REG_VERSION/4] = VN_VERSION_1_0;
	priv->regs[VN_REG_CAP/4] = VN_CAP_MSI | VN_CAP_MODER;

	/* initial tx kthread */
	init_waitqueue_head(&priv->wq);   // wq must be initialized before the engine thread can use it
	priv->engine = kthread_run(vnic_engine_thread, priv, "vnic-l1-engine");
	if (IS_ERR(priv->engine)) {
		ret = PTR_ERR(priv->engine);
		priv->engine = NULL;
		goto free_netdev;   // falls into the existing error-label chain
	}

	/* allocate tx ring and rx ring */
	ret = vnic_ring_alloc(&priv->tx_ring, VNIC_TX_RING_SIZE);
	if(ret){
		ret = -ENOMEM;
		goto free_engine; // netdev has been allocated
	}

	ret = vnic_ring_alloc(&priv->rx_ring, VNIC_RX_RING_SIZE);
	if(ret){
		ret = -ENOMEM;
		goto free_tx_ring;
	}

	/* write ring register */

	// tx
	u64 tx_base = (u64)(unsigned long)priv->tx_ring.desc;
	vnic_reg_write(priv, VN_REG_TDBAL, lower_32_bits(tx_base));
	vnic_reg_write(priv, VN_REG_TDBAH, upper_32_bits(tx_base));
	vnic_reg_write(priv, VN_REG_TDLEN, priv->tx_ring.count * sizeof(struct vn_desc));
	vnic_reg_write(priv, VN_REG_TDH, priv->tx_ring.next_to_clean);
	priv->regs[VN_REG_TDT / 4] = priv->tx_ring.next_to_use; // write directly (not via vnic_reg_write) so this doesn't ring the doorbell

	// rx
	u64 rx_base = (u64)(unsigned long)priv->rx_ring.desc;
	vnic_reg_write(priv, VN_REG_RDBAL, lower_32_bits(rx_base));
	vnic_reg_write(priv, VN_REG_RDBAH, upper_32_bits(rx_base));
	vnic_reg_write(priv, VN_REG_RDLEN, priv->rx_ring.count * sizeof(struct vn_desc));
	vnic_reg_write(priv, VN_REG_RDH, priv->rx_ring.next_to_clean);
	priv->regs[VN_REG_RDT / 4] = priv->rx_ring.next_to_use; // write directly (not via vnic_reg_write) so this doesn't ring the doorbell
	


	/* regisiter device, should be the last movement */
	if ((ret = register_netdev(netdev))) {
		printk("vnic: error %i registering device \"%s\"\n",
				ret, netdev->name);
		/* not registered yet, skip unregister_netdev() */
		ret = -ENODEV;
		goto free_rx_ring;
	}
	netdev_info(netdev, "VN1000 Level 1 loaded (ID=0x%08x)\n", vnic_reg_read(priv, VN_REG_ID));
	return ret;
	

free_rx_ring:
	vnic_ring_free(&priv->rx_ring);
free_tx_ring:
	vnic_ring_free(&priv->tx_ring);
free_engine:
	kthread_stop(priv->engine);
free_netdev:
	free_netdev(netdev);
	netdev = NULL;
	return ret;
}


module_init(vnic_init_module);
module_exit(vnic_cleanup);
