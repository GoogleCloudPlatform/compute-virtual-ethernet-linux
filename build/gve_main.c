// SPDX-License-Identifier: (GPL-2.0 OR MIT)
/* Google virtual Ethernet (gve) driver
 *
 * Copyright (C) 2015-2024 Google LLC
 */

#include "gve_linux_version.h"
#include <linux/bitmap.h>
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
#include <linux/bpf.h>
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
#include <linux/cpumask.h>
#include <linux/etherdevice.h>
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
#include <linux/filter.h>
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/sched.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
#include <net/netdev_queues.h>
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */
#include <net/sch_generic.h>
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
#include <net/xdp_sock_drv.h>
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
#include "gve.h"
#include "gve_dqo.h"
#include "gve_adminq.h"
#include "gve_register.h"
#include "gve_utils.h"
#include "gve_mailbox.h"

#define GVE_DEFAULT_RX_COPYBREAK	(256)

#define DEFAULT_MSG_LEVEL	(NETIF_MSG_DRV | NETIF_MSG_LINK)
#define GVE_VERSION		 "1.0.0-580-63edec6b3b1c-00a1fb2ed825-oot"
#define GVE_VERSION_PREFIX	"GVE-"

// Minimum amount of time between queue kicks in msec (10 seconds)
#define MIN_TX_TIMEOUT_GAP (1000 * 10)

char gve_driver_name[] = "gve";
const char gve_version_str[] = GVE_VERSION;
static const char gve_version_prefix[] = GVE_VERSION_PREFIX;

static netdev_features_t gve_features_check(struct sk_buff *skb,
					    struct net_device *dev,
					    netdev_features_t features)
{
	struct gve_priv *priv = netdev_priv(dev);

	if (!gve_is_gqi(priv))
		return gve_features_check_dqo(skb, dev, features);

	return features;
}

static netdev_tx_t gve_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct gve_priv *priv = netdev_priv(dev);

	if (gve_is_gqi(priv))
		return gve_tx(skb, dev);
	else
		return gve_tx_dqo(skb, dev);
}

static void gve_get_stats(struct net_device *dev, struct rtnl_link_stats64 *s)
{
	struct gve_priv *priv = netdev_priv(dev);
	u64 rx_dropped, tx_dropped;
	unsigned int start;
	u64 packets, bytes;
	int num_tx_queues;
	int ring;

	num_tx_queues = gve_num_tx_queues(priv);
	if (priv->rx) {
		for (ring = 0; ring < priv->rx_cfg.num_queues; ring++) {
			do {
				start =
				  u64_stats_fetch_begin(&priv->rx[ring].statss);
				packets = priv->rx[ring].rpackets;
				bytes = priv->rx[ring].rbytes;
				rx_dropped = priv->rx[ring].rx_skb_alloc_fail +
					     priv->rx[ring].rx_buf_alloc_fail +
					     priv->rx[ring].rx_desc_err_dropped_pkt +
					     priv->rx[ring].xdp_tx_errors +
					     priv->rx[ring].xdp_redirect_errors;
			} while (u64_stats_fetch_retry(&priv->rx[ring].statss,
						       start));
			s->rx_packets += packets;
			s->rx_bytes += bytes;
			s->rx_dropped += rx_dropped;
		}
	}
	if (priv->tx) {
		for (ring = 0; ring < num_tx_queues; ring++) {
			do {
				start =
				  u64_stats_fetch_begin(&priv->tx[ring].statss);
				packets = priv->tx[ring].pkt_done;
				bytes = priv->tx[ring].bytes_done;
				tx_dropped = priv->tx[ring].dropped_pkt +
					     priv->tx[ring].xdp_xmit_errors;
			} while (u64_stats_fetch_retry(&priv->tx[ring].statss,
						       start));
			s->tx_packets += packets;
			s->tx_bytes += bytes;
			s->tx_dropped += tx_dropped;
		}
	}

	if (priv->adapter->mailbox_mode) {
		struct gve_hw_link_stats mbx_link_stats;
		struct gve_adapter *adapter = priv->adapter;

		do {
			start = u64_stats_fetch_begin(&adapter->mbx_link_stats_sync);
			mbx_link_stats = adapter->mbx_link_stats;
		} while (u64_stats_fetch_retry(&adapter->mbx_link_stats_sync, start));

		s->rx_missed_errors = mbx_link_stats.no_rx_buffer_drops;
		s->rx_errors = mbx_link_stats.rx_errors;
		s->tx_errors = mbx_link_stats.tx_errors;
		s->rx_length_errors = mbx_link_stats.rx_length_errors;
		s->rx_dropped += mbx_link_stats.rx_dropped;
		s->tx_dropped += mbx_link_stats.tx_dropped;
	}
}
#if (LINUX_VERSION_CODE < KERNEL_VERSION(4,11,0)) || (RHEL_VERSION_LTE(7,6))
static struct rtnl_link_stats64 *
backport_gve_get_stats(struct net_device *dev, struct rtnl_link_stats64 *s) {
	gve_get_stats(dev, s);
	return s;
}
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,11.0) */

static int gve_alloc_flow_rule_caches(struct gve_priv *priv)
{
	struct gve_flow_rules_cache *flow_rules_cache = &priv->flow_rules_cache;
	int err = 0;

	if (!priv->max_flow_rules)
		return 0;

	priv->flow_rules_bitmap = bitmap_zalloc(priv->max_flow_rules, GFP_KERNEL);
	if (!priv->flow_rules_bitmap) {
		dev_err(&priv->pdev->dev, "Cannot alloc flow rules bitmap\n");
		return -ENOMEM;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0)
	flow_rules_cache->rules_cache =
		kvzalloc_objs(*flow_rules_cache->rules_cache,
			      GVE_FLOW_RULES_CACHE_SIZE);
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	flow_rules_cache->rules_cache = kvcalloc(GVE_FLOW_RULES_CACHE_SIZE,
						 sizeof(*flow_rules_cache->rules_cache),
						 GFP_KERNEL);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	flow_rules_cache->rules_cache = kcalloc(GVE_FLOW_RULES_CACHE_SIZE,
						sizeof(*flow_rules_cache->rules_cache),
						GFP_KERNEL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
#endif
	if (!flow_rules_cache->rules_cache) {
		dev_err(&priv->pdev->dev, "Cannot alloc flow rules cache\n");
		err = -ENOMEM;
		goto free_bitmap;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	flow_rules_cache->rule_ids_cache =
		kvcalloc(GVE_FLOW_RULE_IDS_CACHE_SIZE, sizeof(*flow_rules_cache->rule_ids_cache),
			 GFP_KERNEL);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	flow_rules_cache->rule_ids_cache = kcalloc(GVE_FLOW_RULE_IDS_CACHE_SIZE,
						   sizeof(*flow_rules_cache->rule_ids_cache),
						   GFP_KERNEL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	if (!flow_rules_cache->rule_ids_cache) {
		dev_err(&priv->pdev->dev, "Cannot alloc flow rule ids cache\n");
		err = -ENOMEM;
		goto free_rules_cache;
	}

	return 0;

free_rules_cache:
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	kvfree(flow_rules_cache->rules_cache);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	kfree(flow_rules_cache->rules_cache);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	flow_rules_cache->rules_cache = NULL;
free_bitmap:
	bitmap_free(priv->flow_rules_bitmap);
	priv->flow_rules_bitmap = NULL;
	return err;
}

static void gve_free_flow_rule_caches(struct gve_priv *priv)
{
	struct gve_flow_rules_cache *flow_rules_cache = &priv->flow_rules_cache;

	bitmap_free(priv->flow_rules_bitmap);
	priv->flow_rules_bitmap = NULL;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	kvfree(flow_rules_cache->rule_ids_cache);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	kfree(flow_rules_cache->rule_ids_cache);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	flow_rules_cache->rule_ids_cache = NULL;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	kvfree(flow_rules_cache->rules_cache);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	kfree(flow_rules_cache->rules_cache);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	flow_rules_cache->rules_cache = NULL;
}

int gve_configure_rss(struct gve_priv *priv,
		      struct ethtool_rxfh_param *rxfh)
{
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;
	struct ethtool_rxfh_param local_rxfh;

	if (!ops->configure_rss)
		return -EOPNOTSUPP;

	memcpy(&local_rxfh, rxfh, sizeof(local_rxfh));

	if (local_rxfh.indir) {
		if (rxfh->indir_size != priv->rss_lut_size)
			return -EINVAL;
	} else if (priv->cache_rss_config) {
		local_rxfh.indir = priv->rss_config.hash_lut;
	}

	if (local_rxfh.key) {
		if (rxfh->key_size != priv->rss_key_size)
			return -EINVAL;
	} else if (priv->cache_rss_config) {
		local_rxfh.key = priv->rss_config.hash_key;
	}

	return ops->configure_rss(priv->adapter, &local_rxfh);
}

static int gve_alloc_rss_config_cache(struct gve_priv *priv)
{
	struct gve_rss_config *rss_config = &priv->rss_config;

	rss_config->hash_key = kcalloc(priv->rss_key_size,
				       sizeof(rss_config->hash_key[0]),
				       GFP_KERNEL);
	if (!rss_config->hash_key)
		return -ENOMEM;

	rss_config->hash_lut = kcalloc(priv->rss_lut_size,
				       sizeof(rss_config->hash_lut[0]),
				       GFP_KERNEL);
	if (!rss_config->hash_lut)
		goto free_rss_key_cache;

	return 0;

free_rss_key_cache:
	kfree(rss_config->hash_key);
	rss_config->hash_key = NULL;
	return -ENOMEM;
}

static void gve_free_rss_config_cache(struct gve_priv *priv)
{
	struct gve_rss_config *rss_config = &priv->rss_config;

	kfree(rss_config->hash_key);
	kfree(rss_config->hash_lut);

	memset(rss_config, 0, sizeof(*rss_config));
}

int gve_alloc_counter_array(struct gve_priv *priv)
{
	priv->counter_array =
		dma_alloc_coherent(&priv->pdev->dev,
				   priv->num_event_counters *
				   sizeof(*priv->counter_array),
				   &priv->counter_array_bus, GFP_KERNEL);
	if (!priv->counter_array)
		return -ENOMEM;

	return 0;
}

void gve_free_counter_array(struct gve_priv *priv)
{
	if (!priv->counter_array)
		return;

	dma_free_coherent(&priv->pdev->dev,
			  priv->num_event_counters *
			  sizeof(*priv->counter_array),
			  priv->counter_array, priv->counter_array_bus);
	priv->counter_array = NULL;
}

/* NIC requests to report stats */
static void gve_stats_report_task(struct work_struct *work)
{
	struct gve_priv *priv = container_of(work, struct gve_priv,
					     stats_report_task);
	if (gve_get_do_report_stats(priv->adapter)) {
		gve_handle_report_stats(priv);
		gve_clear_do_report_stats(priv->adapter);
	}
}

static void gve_stats_report_schedule(struct gve_priv *priv)
{
	if (!gve_get_probe_in_progress(priv->adapter) &&
	    !gve_get_reset_in_progress(priv->adapter)) {
		gve_set_do_report_stats(priv->adapter);
		queue_work(priv->gve_wq, &priv->stats_report_task);
	}
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(4,15,0)
static void gve_stats_report_timer(unsigned long data) {
	struct gve_priv *priv = (struct gve_priv *)data;
	mod_timer(&priv->stats_report_timer,
		  round_jiffies(jiffies + msecs_to_jiffies(priv->stats_report_timer_period)));
	gve_stats_report_schedule(priv);
}
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(4,15,0) */
static void gve_stats_report_timer(struct timer_list *t)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) || (RHEL_VERSION_GTE(9,8) && RHEL_VERSION_LT(10,0)) || RHEL_VERSION_GTE(10,2)
	struct gve_priv *priv = timer_container_of(priv, t,
						   stats_report_timer);
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(6,16,0) || (RHEL_VERSION_GTE(9,8) && RHEL_VERSION_LT(10,0)) || RHEL_VERSION_GTE(10,2) */
	struct gve_priv *priv = from_timer(priv, t, stats_report_timer);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) || (RHEL_VERSION_GTE(9,8) && RHEL_VERSION_LT(10,0)) || RHEL_VERSION_GTE(10,2) */

	mod_timer(&priv->stats_report_timer,
		  round_jiffies(jiffies +
		  msecs_to_jiffies(priv->stats_report_timer_period)));
	gve_stats_report_schedule(priv);
}
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,15,0) */

static int gve_alloc_stats_report(struct gve_priv *priv)
{
	int tx_stats_num, rx_stats_num;

	tx_stats_num = (GVE_TX_STATS_REPORT_NUM + NIC_TX_STATS_REPORT_NUM) *
				priv->tx_cfg.max_queues;
	rx_stats_num = (GVE_RX_STATS_REPORT_NUM + NIC_RX_STATS_REPORT_NUM) *
				priv->rx_cfg.max_queues;
#if !defined(struct_size) || !defined(size_add)
	priv->stats_report_len = sizeof(*priv->stats_report) + sizeof((priv->stats_report)->stats[0]) * (tx_stats_num + rx_stats_num);
#else
	priv->stats_report_len = struct_size(priv->stats_report, stats,
					     size_add(tx_stats_num, rx_stats_num));
#endif
	priv->stats_report =
		dma_alloc_coherent(&priv->pdev->dev, priv->stats_report_len,
				   &priv->stats_report_bus, GFP_KERNEL);
	if (!priv->stats_report)
		return -ENOMEM;
	/* Set up timer for the report-stats task */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4,15,0)
	setup_timer(&priv->stats_report_timer, gve_stats_report_timer,
		    (unsigned long)priv);
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(4,15,0) */
	timer_setup(&priv->stats_report_timer, gve_stats_report_timer, 0);
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,15,0) */
	priv->stats_report_timer_period = GVE_STATS_REPORT_TIMER_PERIOD;
	return 0;
}

static void gve_free_stats_report(struct gve_priv *priv)
{
	if (!priv->stats_report)
		return;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,15,0)
	timer_delete_sync(&priv->stats_report_timer);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,15,0) */
	del_timer_sync(&priv->stats_report_timer);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,15,0) */
	dma_free_coherent(&priv->pdev->dev, priv->stats_report_len,
			  priv->stats_report, priv->stats_report_bus);
	priv->stats_report = NULL;
}

static irqreturn_t gve_intr(int irq, void *arg)
{
	struct gve_notify_block *block = arg;
	struct gve_priv *priv = block->priv;

	iowrite32be(GVE_IRQ_MASK, gve_irq_doorbell(priv, block));
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3,19,0) || RHEL_VERSION_GTE(7, 3)
	napi_schedule_irqoff(&block->napi);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(3,19,0) || RHEL_VERSION_GTE(7, 3) */
	napi_schedule(&block->napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(3,19,0) || RHEL_VERSION_GTE(7, 3) */
	return IRQ_HANDLED;
}

static irqreturn_t gve_intr_dqo(int irq, void *arg)
{
	struct gve_notify_block *block = arg;

	/* Interrupts are automatically masked */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3,19,0) || RHEL_VERSION_GTE(7, 3)
	napi_schedule_irqoff(&block->napi);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(3,19,0) || RHEL_VERSION_GTE(7, 3) */
	napi_schedule(&block->napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(3,19,0) || RHEL_VERSION_GTE(7, 3) */
	return IRQ_HANDLED;
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,11,0))
static int gve_is_napi_on_home_cpu(struct gve_priv *priv, u32 irq)
{
	int cpu_curr = smp_processor_id();
	const struct cpumask *aff_mask;

	aff_mask = irq_get_effective_affinity_mask(irq);
	if (unlikely(!aff_mask))
		return 1;

	return cpumask_test_cpu(cpu_curr, aff_mask);
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,11,0)) */

int gve_napi_poll(struct napi_struct *napi, int budget)
{
	struct gve_notify_block *block;
	__be32 __iomem *irq_doorbell;
	bool reschedule = false;
	struct gve_priv *priv;
	int work_done = 0;

	block = container_of(napi, struct gve_notify_block, napi);
	priv = block->priv;

	if (block->tx) {
		if (block->tx->q_num < priv->tx_cfg.num_queues)
			reschedule |= gve_tx_poll(block, budget);
		else if (budget)
			reschedule |= gve_xdp_poll(block, budget);
	}

	if (!budget)
		return 0;

	if (block->rx) {
		work_done = gve_rx_poll(block, budget);

		/* Poll XSK TX as part of RX NAPI. Setup re-poll based on max of
		 * TX and RX work done.
		 */
		if (priv->xdp_prog) {
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0))
			work_done = max_t(int, work_done,
					  gve_xsk_tx_poll(block, budget));
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) */
		}

		reschedule |= work_done == budget;
	}

	if (reschedule)
		return budget;

       /* Complete processing - don't unmask irq if busy polling is enabled */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0) || RHEL_VERSION_GTE(7, 5)
	if (likely(napi_complete_done(napi, work_done))) 
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(3,19,0) || RHEL_VERSION_GTE(7, 3)
		napi_complete_done(napi, work_done);
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(3,19,0) || RHEL_VERSION_LT(7, 3) */
	napi_complete(napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0) || RHEL_VERSION_GTE(7, 5) */
	{
		irq_doorbell = gve_irq_doorbell(priv, block);
		iowrite32be(GVE_IRQ_ACK | GVE_IRQ_EVENT, irq_doorbell);

		/* Ensure IRQ ACK is visible before we check pending work.
		 * If queue had issued updates, it would be truly visible.
		 */
		mb();

		if (block->tx)
			reschedule |= gve_tx_clean_pending(priv, block->tx);
		if (block->rx)
			reschedule |= gve_rx_work_pending(block->rx);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,7,0) || RHEL_VERSION_GTE(9,4) || (RHEL_VERSION_GTE(8,10) && RHEL_VERSION_LT(9,0))
		if (reschedule && napi_schedule(napi))
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,7,0) || RHEL_VERSION_GTE(9,4) || (RHEL_VERSION_GTE(8,10) && RHEL_VERSION_LT(9,0)) */
			if (reschedule && napi_reschedule(napi))
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,7,0) || RHEL_VERSION_GTE(9,4) || (RHEL_VERSION_GTE(8,10) && RHEL_VERSION_LT(9,0)) */
				iowrite32be(GVE_IRQ_MASK, irq_doorbell);
	}
	return work_done;
}

int gve_napi_poll_dqo(struct napi_struct *napi, int budget)
{
	struct gve_notify_block *block =
		container_of(napi, struct gve_notify_block, napi);
	struct gve_priv *priv = block->priv;
	bool reschedule = false;
	int work_done = 0;

	if (block->tx) {
		if (block->tx->q_num < priv->tx_cfg.num_queues)
			reschedule |= gve_tx_poll_dqo(block, /*do_clean=*/true);
		else
			reschedule |= gve_xdp_poll_dqo(block);
	}

	if (!budget)
		return 0;

	if (block->rx) {
		work_done = gve_rx_poll_dqo(block, budget);

		/* Poll XSK TX as part of RX NAPI. Setup re-poll based on if
		 * either datapath has more work to do.
		 */
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0))
		if (priv->xdp_prog)
			reschedule |= gve_xsk_tx_poll_dqo(block, budget);
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) */
		reschedule |= work_done == budget;
	}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,11,0))
	if (reschedule) {
		/* Reschedule by returning budget only if already on the correct
		 * cpu.
		 */
		if (likely(gve_is_napi_on_home_cpu(priv, block->irq)))
			return budget;

		/* If not on the cpu with which this queue's irq has affinity
		 * with, we avoid rescheduling napi and arm the irq instead so
		 * that napi gets rescheduled back eventually onto the right
		 * cpu.
		 */
		if (work_done == budget)
			work_done--;
	}
#else /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,11,0)) */
	if (reschedule) {
		return budget;
	}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,11,0)) */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0) || RHEL_VERSION_GTE(7, 5)
	if (likely(napi_complete_done(napi, work_done))) 
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(3,19,0) || RHEL_VERSION_GTE(7, 3)
		napi_complete_done(napi, work_done);
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(3,19,0) || RHEL_VERSION_LT(7, 3) */
	napi_complete(napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0) || RHEL_VERSION_GTE(7, 5) */
	{
		/* Enable interrupts again.
		 *
		 * We don't need to repoll afterwards because HW supports the
		 * PCI MSI-X PBA feature.
		 *
		 * Another interrupt would be triggered if a new event came in
		 * since the last one.
		 */
		gve_write_irq_doorbell_dqo(priv, block,
					   GVE_ITR_NO_UPDATE_DQO | GVE_ITR_ENABLE_BIT_DQO);
	}

	return work_done;
}

static void gve_free_notify_blocks(struct gve_priv *priv) {
	pci_disable_msix(priv->pdev);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	kvfree(priv->ntfy_blocks);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	kfree(priv->ntfy_blocks);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	priv->ntfy_blocks = NULL;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	kvfree(priv->msix_vectors);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	kfree(priv->msix_vectors);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	priv->msix_vectors = NULL;
}

static const struct cpumask *gve_get_node_mask(struct gve_priv *priv)
{
	if (priv->numa_node == NUMA_NO_NODE)
		return cpu_all_mask;
	else
		return cpumask_of_node(priv->numa_node);
}

static int gve_alloc_notify_blocks(struct gve_priv *priv)
{
	int num_vecs_requested = priv->num_ntfy_blks + 1;
	int vecs_enabled;
	int err;
	int i;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0)
	priv->msix_vectors = kvzalloc_objs(*priv->msix_vectors,
					   num_vecs_requested);
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	priv->msix_vectors = kvcalloc(num_vecs_requested,
				      sizeof(*priv->msix_vectors), GFP_KERNEL);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	priv->msix_vectors = kcalloc(num_vecs_requested,
				     sizeof(*priv->msix_vectors), GFP_KERNEL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
#endif
	if (!priv->msix_vectors)
		return -ENOMEM;
	for (i = 0; i < num_vecs_requested; i++)
		priv->msix_vectors[i].entry = i;

	/* Enable range */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3,14,0)
	vecs_enabled = pci_enable_msix_range(priv->pdev, priv->msix_vectors,
					     GVE_MIN_MSIX, num_vecs_requested);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(3,14,0) */
	vecs_enabled = pci_enable_msix(priv->pdev, priv->msix_vectors,
				       num_vecs_requested);
	if (!vecs_enabled) {
		vecs_enabled = num_vecs_requested;
	}
	else
		if (vecs_enabled > 0) {
			if (vecs_enabled >= GVE_MIN_MSIX) {
				vecs_enabled = pci_enable_msix(priv->pdev,
							       priv->msix_vectors,
							       GVE_MIN_MSIX);
				if (vecs_enabled) {
					dev_err(&priv->pdev->dev,
						"Could not enable min msix %d error %d\n",
						GVE_MIN_MSIX, vecs_enabled);
					err = vecs_enabled;
					goto abort_with_msix_vectors;
				}
			else {
				vecs_enabled = GVE_MIN_MSIX;
			}
		}
		else {
			dev_err(&priv->pdev->dev,
				"Could not enable msix error %d\n",
				vecs_enabled);
			err = vecs_enabled;
			goto abort_with_msix_vectors;
		}
	}
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(3,14,0) */
	
	if (vecs_enabled < 0) {
		dev_err(&priv->pdev->dev, "Could not enable min msix %d/%d\n",
			GVE_MIN_MSIX, vecs_enabled);
		err = vecs_enabled;
		goto abort;
	}

	/* Shrink max queues according to number of vectors */
	if (vecs_enabled != num_vecs_requested) {
		int new_num_ntfy_blks = (vecs_enabled - 1) & ~0x1;
		int vecs_per_type = new_num_ntfy_blks / 2;
		int vecs_left = new_num_ntfy_blks % 2;

		priv->num_ntfy_blks = new_num_ntfy_blks;
		priv->tx_cfg.max_queues = min_t(int, priv->tx_cfg.max_queues,
						vecs_per_type);
		priv->rx_cfg.max_queues = min_t(int, priv->rx_cfg.max_queues,
						vecs_per_type + vecs_left);
		dev_err(&priv->pdev->dev,
			"Could not enable desired msix, only enabled %d, adjusting tx max queues to %d, and rx max queues to %d\n",
			vecs_enabled, priv->tx_cfg.max_queues,
			priv->rx_cfg.max_queues);
		if (priv->tx_cfg.num_queues > priv->tx_cfg.max_queues)
			priv->tx_cfg.num_queues = priv->tx_cfg.max_queues;
		if (priv->rx_cfg.num_queues > priv->rx_cfg.max_queues)
			priv->rx_cfg.num_queues = priv->rx_cfg.max_queues;
		if (priv->mgmt_msix_idx > priv->num_ntfy_blks)
			priv->mgmt_msix_idx = priv->num_ntfy_blks;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	priv->ntfy_blocks = kvzalloc(priv->num_ntfy_blks *
				     sizeof(*priv->ntfy_blocks), GFP_KERNEL);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	priv->ntfy_blocks = kcalloc(1,
				    priv->num_ntfy_blks * sizeof(*priv->ntfy_blocks),
				    GFP_KERNEL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	if (!priv->ntfy_blocks) {
		err = -ENOMEM;
		goto abort;
	}

	return 0;
abort:
	gve_free_notify_blocks(priv);
	return err;
}


static int gve_setup_notify_blocks(struct gve_priv *priv)
{
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;
	const struct cpumask *node_mask;
	unsigned int cur_cpu;
	int i, j;
	int err;

	/* Setup Management Vector */
	if (ops->setup_mgmt_irq) {
		err = ops->setup_mgmt_irq(priv->adapter);
		if (err) {
			dev_err(&priv->pdev->dev,
				"Did not receive management vector.\n");
			return err;
		}
	}

	node_mask = gve_get_node_mask(priv);
	cur_cpu = cpumask_first(node_mask);
	/* Setup the other blocks */
	for (i = 0; i < priv->num_ntfy_blks; i++) {
		struct gve_notify_block *block = &priv->ntfy_blocks[i];
		int msix_idx = gve_ntfy_to_msix_idx(priv, i);

		snprintf(block->name, sizeof(block->name), "gve-ntfy-blk%d@pci:%s",
			 i, pci_name(priv->pdev));
		block->priv = priv;
		err = request_irq(priv->msix_vectors[msix_idx].vector,
				  gve_is_gqi(priv) ? gve_intr : gve_intr_dqo,
				  IRQF_NO_AUTOEN, block->name, block);
		if (err) {
			dev_err(&priv->pdev->dev,
				"Failed to receive msix vector %d\n", i);
			goto abort_with_some_ntfy_blocks;
		}
		block->irq = priv->msix_vectors[msix_idx].vector;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5,17,0)
		irq_set_affinity_and_hint(block->irq,
					  cpumask_of(cur_cpu));
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5,17,0) */
		irq_set_affinity_hint(block->irq, cpumask_of(cur_cpu));
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(5,17,0) */

		cur_cpu = cpumask_next(cur_cpu, node_mask);
		/* Wrap once CPUs in the node have been exhausted, or when
		 * starting RX queue affinities. TX and RX queues of the same
		 * index share affinity.
		 */
		if (cur_cpu >= nr_cpu_ids ||
		    (i + 1) == priv->tx_cfg.max_queues)
			cur_cpu = cpumask_first(node_mask);
	}

	return 0;
abort_with_some_ntfy_blocks:
	for (j = 0; j < i; j++) {
		struct gve_notify_block *block = &priv->ntfy_blocks[j];
		int msix_idx = gve_ntfy_to_msix_idx(priv, j);

		irq_set_affinity_hint(priv->msix_vectors[msix_idx].vector,
				      NULL);
		free_irq(priv->msix_vectors[msix_idx].vector, block);
		block->irq = 0;
	}
	if (ops->teardown_mgmt_irq)
		ops->teardown_mgmt_irq(priv->adapter);
	return err;
}

static void gve_teardown_notify_blocks(struct gve_priv *priv)
{
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;
	int i;

	if (!priv->ntfy_blocks)
		return;

	for (i = 0; i < priv->num_ntfy_blks; i++) {
		struct gve_notify_block *block = &priv->ntfy_blocks[i];
		int msix_idx = gve_ntfy_to_msix_idx(priv, i);

		irq_set_affinity_hint(priv->msix_vectors[msix_idx].vector,
				      NULL);
		free_irq(priv->msix_vectors[msix_idx].vector, block);
		block->irq = 0;
	}

	if (ops->teardown_mgmt_irq)
		ops->teardown_mgmt_irq(priv->adapter);
}

static void gve_free_control_plane_resources(struct gve_priv *priv)
{
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
	bitmap_free(priv->xsk_pools);
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
	priv->xsk_pools = NULL;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	kvfree(priv->ptype_lut_dqo);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	kfree(priv->ptype_lut_dqo);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	priv->ptype_lut_dqo = NULL;

	gve_free_notify_blocks(priv);
	gve_free_stats_report(priv);
	gve_free_rss_config_cache(priv);
	gve_free_flow_rule_caches(priv);
}

static int gve_alloc_control_plane_resources(struct gve_priv *priv)
{
	int err;

	err = gve_alloc_flow_rule_caches(priv);
	if (err)
		return err;
	err = gve_alloc_rss_config_cache(priv);
	if (err)
		goto abort;
	err = gve_alloc_stats_report(priv);
	if (err)
		goto abort;
	err = gve_alloc_notify_blocks(priv);
	if (err)
		goto abort;

	if (!gve_is_gqi(priv)) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0)
		priv->ptype_lut_dqo = kvzalloc_obj(*priv->ptype_lut_dqo);
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
		priv->ptype_lut_dqo = kvzalloc(sizeof(*priv->ptype_lut_dqo),
					       GFP_KERNEL);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
		priv->ptype_lut_dqo = kcalloc(1, sizeof(*priv->ptype_lut_dqo),
					      GFP_KERNEL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
#endif
		if (!priv->ptype_lut_dqo) {
			err = -ENOMEM;
			goto abort;
		}
	}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
 	priv->xsk_pools = bitmap_zalloc(priv->rx_cfg.max_queues, GFP_KERNEL);
 	if (!priv->xsk_pools) {
 		err = -ENOMEM;
 		goto abort;
 	}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

	return 0;
abort:
	gve_free_control_plane_resources(priv);
	return err;
}

static int gve_setup_control_plane_resources(struct gve_priv *priv)
{
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;
	int err = 0;

	if (!ops->request_db_info)
		return -ENOENT;
	err = ops->request_db_info(priv->adapter);
	if (err) {
		dev_err(&priv->pdev->dev, "Failed to get db info");
		return err;
	}

	if (!gve_is_gqi(priv)) {
		if (!ops->get_ptype_map) {
			err = -ENOENT;
			goto release_db_resources;
		}
		err = ops->get_ptype_map(priv->adapter);
		if (err) {
			dev_err(&priv->pdev->dev,
				"Failed to get ptype map: err=%d\n", err);
			goto release_db_resources;
		}
	}

	err = gve_init_rss_config(priv, priv->rx_cfg.num_queues);
	if (err) {
		dev_err(&priv->pdev->dev, "Failed to init RSS config");
		goto release_db_resources;
	}

	if (ops->setup_stats_report) {
		err = ops->setup_stats_report(priv->adapter,
					      priv->stats_report_len,
					      priv->stats_report_bus,
					      GVE_STATS_REPORT_TIMER_PERIOD);
		if (err)
			dev_err(&priv->pdev->dev,
				"Failed to report stats: err=%d\n", err);
	}
	gve_set_device_resources_ok(priv->adapter);
	return 0;

release_db_resources:
	if (ops->free_db_resources)
		ops->free_db_resources(priv->adapter);
	return err;
}

/**
 * Request the device to release any allocated shared resources.
 *
 * If any part of the teardown step fails, the failure is documemented, but is
 * otherwise ignored. It is expected that a device reset is triggered
 * immediately after tearing down device resources, which would clear any
 * lingering state on the device.
 */
static void gve_teardown_control_plane_resources(struct gve_priv *priv)
{
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;
	int err;

	/* Tell device its resources are being freed */
	if (gve_get_device_resources_ok(priv->adapter)) {
		err = gve_flow_rules_reset(priv);
		if (err)
			dev_err(&priv->pdev->dev,
				"Failed to reset flow rules: err=%d\n", err);
		/* detach the stats report */
		if (ops->setup_stats_report) {
			ops->setup_stats_report(priv->adapter, 0, 0x0,
						GVE_STATS_REPORT_TIMER_PERIOD);
			if (err)
				dev_err(&priv->pdev->dev,
					"Failed to detach stats report: err=%d\n", err);
		}

		if (ops->free_db_resources)
			ops->free_db_resources(priv->adapter);
	}

	gve_clear_device_resources_ok(priv->adapter);
}

static void gve_uninit_priv(struct gve_priv *priv)
{
	struct gve_adapter *adapter = priv->adapter;

	gve_teardown_notify_blocks(priv);
	gve_teardown_control_plane_resources(priv);
	adapter->ctrl_ops->free_ctrl_plane(adapter);
	/*
	 * Free any resources shared with the device only after we have a
	 * guarantee that the device will not try to access such resources.
	 * Device commands in gve_teardown_control_plane_resources can fail, in
	 * which case, device resources won't be relinquished until
	 * free_ctrl_plane is called to trigger a device reset. */
	gve_free_control_plane_resources(priv);
}

static int gve_unregister_qpl(struct gve_priv *priv,
			      struct gve_queue_page_list *qpl)
{
	int err;

	if (!qpl)
		return 0;

	err = gve_adminq_unregister_page_list(priv, qpl->id);
	if (err) {
		netif_err(priv, drv, priv->dev,
			  "Failed to unregister queue page list %d\n",
			  qpl->id);
		return err;
	}

	priv->num_registered_pages -= qpl->num_entries;
	return 0;
}

static int gve_register_qpl(struct gve_priv *priv,
			    struct gve_queue_page_list *qpl)
{
	int pages;
	int err;

	if (!qpl)
		return 0;

	pages = qpl->num_entries;

	if (pages + priv->num_registered_pages > priv->max_registered_pages) {
		netif_err(priv, drv, priv->dev,
			  "Reached max number of registered pages %llu > %llu\n",
			  pages + priv->num_registered_pages,
			  priv->max_registered_pages);
		return -EINVAL;
	}

	err = gve_adminq_register_page_list(priv, qpl);
	if (err) {
		netif_err(priv, drv, priv->dev,
			  "failed to register queue page list %d\n",
			  qpl->id);
		return err;
	}

	priv->num_registered_pages += pages;
	return 0;
}

static struct gve_queue_page_list *gve_tx_get_qpl(struct gve_priv *priv, int idx)
{
	struct gve_tx_ring *tx = &priv->tx[idx];

	if (gve_is_gqi(priv))
		return tx->tx_fifo.qpl;
	else
		return tx->dqo.qpl;
}

static struct gve_queue_page_list *gve_rx_get_qpl(struct gve_priv *priv, int idx)
{
	struct gve_rx_ring *rx = &priv->rx[idx];

	if (gve_is_gqi(priv))
		return rx->data.qpl;
	else
		return rx->dqo.qpl;
}

static int gve_register_qpls(struct gve_priv *priv)
{
	int num_tx_qpls, num_rx_qpls;
	int err;
	int i;

	priv->num_registered_pages = 0;

	num_tx_qpls = gve_num_tx_qpls(&priv->tx_cfg, gve_is_qpl(priv));
	num_rx_qpls = gve_num_rx_qpls(&priv->rx_cfg, gve_is_qpl(priv));

	for (i = 0; i < num_tx_qpls; i++) {
		err = gve_register_qpl(priv, gve_tx_get_qpl(priv, i));
		if (err)
			return err;
	}

	for (i = 0; i < num_rx_qpls; i++) {
		err = gve_register_qpl(priv, gve_rx_get_qpl(priv, i));
		if (err)
			return err;
	}

	return 0;
}

static int gve_unregister_qpls(struct gve_priv *priv)
{
	int num_tx_qpls, num_rx_qpls;
	int err;
	int i;

	num_tx_qpls = gve_num_tx_qpls(&priv->tx_cfg, gve_is_qpl(priv));
	num_rx_qpls = gve_num_rx_qpls(&priv->rx_cfg, gve_is_qpl(priv));

	for (i = 0; i < num_tx_qpls; i++) {
		err = gve_unregister_qpl(priv, gve_tx_get_qpl(priv, i));
		/* This failure will trigger a reset - no need to clean */
		if (err)
			return err;
	}

	for (i = 0; i < num_rx_qpls; i++) {
		err = gve_unregister_qpl(priv, gve_rx_get_qpl(priv, i));
		/* This failure will trigger a reset - no need to clean */
		if (err)
			return err;
	}
	return 0;
}

static int gve_create_rings(struct gve_priv *priv)
{
	struct gve_adapter *adapter = priv->adapter;
	int err;
	int i;

	if (adapter->ctrl_ops->create_queues) {
		err = adapter->ctrl_ops->create_queues(adapter);
		if (err) {
			netif_err(priv, drv, priv->dev, "failed to create data queues\n");
			/* This failure will trigger a reset - no need to clean
			 * up
			 */
			return err;
		}
	}

	if (gve_is_gqi(priv)) {
		/* Rx data ring has been prefilled with packet buffers at queue
		 * allocation time.
		 *
		 * Write the doorbell to provide descriptor slots and packet
		 * buffers to the NIC.
		 */
		for (i = 0; i < priv->rx_cfg.num_queues; i++)
			gve_rx_write_doorbell(priv, &priv->rx[i]);
	} else {
		for (i = 0; i < priv->rx_cfg.num_queues; i++) {
			/* Post buffers and ring doorbell. */
			gve_rx_post_buffers_dqo(&priv->rx[i]);
		}
	}

	return 0;
}

static void init_xdp_sync_stats(struct gve_priv *priv)
{
	int start_id = gve_xdp_tx_start_queue_id(priv);
	int i;

	/* Init stats */
	for (i = start_id; i < start_id + priv->tx_cfg.num_xdp_queues; i++) {
		int ntfy_idx = gve_tx_idx_to_ntfy(priv, i);

		u64_stats_init(&priv->tx[i].statss);
		priv->tx[i].ntfy_id = ntfy_idx;
	}
}

static void gve_init_sync_stats(struct gve_priv *priv)
{
	int i;

	for (i = 0; i < priv->tx_cfg.num_queues; i++)
		u64_stats_init(&priv->tx[i].statss);

	/* Init stats for XDP TX queues */
	init_xdp_sync_stats(priv);

	for (i = 0; i < priv->rx_cfg.num_queues; i++)
		u64_stats_init(&priv->rx[i].statss);
}

static void gve_tx_get_curr_alloc_cfg(struct gve_priv *priv,
				      struct gve_tx_alloc_rings_cfg *cfg)
{
	cfg->qcfg = &priv->tx_cfg;
	cfg->raw_addressing = !gve_is_qpl(priv);
	cfg->ring_size = priv->tx_desc_cnt;
	cfg->pages_per_qpl = priv->tx_pages_per_qpl;
	cfg->num_xdp_rings = cfg->qcfg->num_xdp_queues;
	cfg->tx = priv->tx;
}

static void gve_tx_stop_rings(struct gve_priv *priv, int num_rings)
{
	int i;

	if (!priv->tx)
		return;

	for (i = 0; i < num_rings; i++) {
		if (gve_is_gqi(priv))
			gve_tx_stop_ring_gqi(priv, i);
		else
			gve_tx_stop_ring_dqo(priv, i);
	}
}

static void gve_tx_start_rings(struct gve_priv *priv, int num_rings)
{
	int i;

	for (i = 0; i < num_rings; i++) {
		if (gve_is_gqi(priv))
			gve_tx_start_ring_gqi(priv, i);
		else
			gve_tx_start_ring_dqo(priv, i);
	}
}

void gve_update_num_qpl_pages(struct gve_priv *priv,
			      struct gve_rx_alloc_rings_cfg *rx_alloc_cfg,
			      struct gve_tx_alloc_rings_cfg *tx_alloc_cfg)
{
	u64 ideal_tx_pages, ideal_rx_pages;
	u16 tx_num_queues, rx_num_queues;
	u64 max_pages, tx_pages;

	if (priv->queue_format == GVE_GQI_QPL_FORMAT) {
		rx_alloc_cfg->pages_per_qpl = rx_alloc_cfg->ring_size;
	} else if (priv->queue_format == GVE_DQO_QPL_FORMAT) {
		/*
		 * We want 2 pages per RX descriptor and half a page per TX descriptor,
		 * which means the fraction ideal_tx_pages / (ideal_tx_pages + ideal_rx_pages)
		 * of the pages we allocate should be for TX. Shrink proportionally as
		 * necessary to avoid allocating more than max_registered_pages total pages.
		 */
		BUG_ON(tx_alloc_cfg->qcfg->num_queues == 0);
		BUG_ON(rx_alloc_cfg->qcfg_rx->num_queues == 0);
		tx_num_queues = tx_alloc_cfg->qcfg->num_queues;
		rx_num_queues = rx_alloc_cfg->qcfg_rx->num_queues;

		BUG_ON(tx_alloc_cfg->ring_size == 0);
		BUG_ON(rx_alloc_cfg->ring_size == 0);
		ideal_tx_pages = tx_alloc_cfg->ring_size * tx_num_queues / 2;
		ideal_rx_pages = rx_alloc_cfg->ring_size * rx_num_queues * 2;

		BUG_ON(priv->max_registered_pages == 0);
		max_pages = min(priv->max_registered_pages, ideal_tx_pages + ideal_rx_pages);

		tx_pages = (max_pages * ideal_tx_pages) / (ideal_tx_pages + ideal_rx_pages);
		tx_alloc_cfg->pages_per_qpl = tx_pages / tx_num_queues;
		rx_alloc_cfg->pages_per_qpl = (max_pages - tx_pages) / rx_num_queues;
	}
}

static int gve_queues_mem_alloc(struct gve_priv *priv,
				struct gve_tx_alloc_rings_cfg *tx_alloc_cfg,
				struct gve_rx_alloc_rings_cfg *rx_alloc_cfg)
{
	int err;

	gve_update_num_qpl_pages(priv, rx_alloc_cfg, tx_alloc_cfg);

	if (gve_is_gqi(priv))
		err = gve_tx_alloc_rings_gqi(priv, tx_alloc_cfg);
	else
		err = gve_tx_alloc_rings_dqo(priv, tx_alloc_cfg);
	if (err)
		return err;

	if (gve_is_gqi(priv))
		err = gve_rx_alloc_rings_gqi(priv, rx_alloc_cfg);
	else
		err = gve_rx_alloc_rings_dqo(priv, rx_alloc_cfg);
	if (err)
		goto free_tx;

	return 0;

free_tx:
	if (gve_is_gqi(priv))
		gve_tx_free_rings_gqi(priv, tx_alloc_cfg);
	else
		gve_tx_free_rings_dqo(priv, tx_alloc_cfg);
	return err;
}

static int gve_destroy_rings(struct gve_adapter *adapter)
{
	struct gve_priv *priv = adapter->priv;
	int num_tx_queues = gve_num_tx_queues(priv);
	int err;

	if (!priv->adapter->mailbox_mode) {
	err = gve_adminq_destroy_tx_queues(priv, 0, num_tx_queues);
	if (err) {
		netif_err(priv, drv, priv->dev,
			  "failed to destroy tx queues\n");
		/* This failure will trigger a reset - no need to clean up */
		return err;
	}
	netif_dbg(priv, drv, priv->dev, "destroyed tx queues\n");
	err = gve_adminq_destroy_rx_queues(priv, priv->rx_cfg.num_queues);
	if (err) {
		netif_err(priv, drv, priv->dev,
			  "failed to destroy rx queues\n");
		/* This failure will trigger a reset - no need to clean up */
		return err;
	}
	netif_dbg(priv, drv, priv->dev, "destroyed rx queues\n");
	}
	return 0;
}

static void gve_queues_mem_free(struct gve_priv *priv,
				struct gve_tx_alloc_rings_cfg *tx_cfg,
				struct gve_rx_alloc_rings_cfg *rx_cfg)
{
	if (gve_is_gqi(priv)) {
		gve_tx_free_rings_gqi(priv, tx_cfg);
		gve_rx_free_rings_gqi(priv, rx_cfg);
	} else {
		gve_tx_free_rings_dqo(priv, tx_cfg);
		gve_rx_free_rings_dqo(priv, rx_cfg);
	}
}

int gve_alloc_page(struct gve_priv *priv, struct device *dev,
		   struct page **page, dma_addr_t *dma,
		   enum dma_data_direction dir, gfp_t gfp_flags)
{
	*page = alloc_pages_node(priv->numa_node, gfp_flags, 0);
	if (!*page) {
		priv->page_alloc_fail++;
		return -ENOMEM;
	}
	*dma = dma_map_page(dev, *page, 0, PAGE_SIZE, dir);
	if (dma_mapping_error(dev, *dma)) {
		priv->dma_mapping_error++;
		put_page(*page);
		return -ENOMEM;
	}
	return 0;
}

struct gve_queue_page_list *gve_alloc_queue_page_list(struct gve_priv *priv,
						      u32 id, int pages)
{
	struct gve_queue_page_list *qpl;
	int err;
	int i;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0)
	qpl = kvzalloc_obj(*qpl);
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	qpl = kvzalloc(sizeof(*qpl), GFP_KERNEL);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	qpl = kcalloc(1, sizeof(*qpl), GFP_KERNEL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
#endif
	if (!qpl)
		return NULL;

	qpl->id = id;
	qpl->num_entries = 0;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0)
	qpl->pages = kvzalloc_objs(*qpl->pages, pages);
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	qpl->pages = kvcalloc(pages, sizeof(*qpl->pages), GFP_KERNEL);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	qpl->pages = kcalloc(pages, sizeof(*qpl->pages), GFP_KERNEL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
#endif
	if (!qpl->pages)
		goto abort;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0)
	qpl->page_buses = kvzalloc_objs(*qpl->page_buses, pages);
#else
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	qpl->page_buses = kvcalloc(pages, sizeof(*qpl->page_buses),
				   GFP_KERNEL);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	qpl->page_buses = kcalloc(pages, sizeof(*qpl->page_buses), GFP_KERNEL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
#endif
	if (!qpl->page_buses)
		goto abort;

	for (i = 0; i < pages; i++) {
		err = gve_alloc_page(priv, &priv->pdev->dev, &qpl->pages[i],
				     &qpl->page_buses[i],
				     gve_qpl_dma_dir(priv, id), GFP_KERNEL);
		if (err)
			goto abort;
		qpl->num_entries++;
	}

	return qpl;

abort:
	gve_free_queue_page_list(priv, qpl, id);
	return NULL;
}

void gve_free_page(struct device *dev, struct page *page, dma_addr_t dma,
		   enum dma_data_direction dir)
{
	if (!dma_mapping_error(dev, dma))
		dma_unmap_page(dev, dma, PAGE_SIZE, dir);
	if (page)
		put_page(page);
}

void gve_free_queue_page_list(struct gve_priv *priv,
			      struct gve_queue_page_list *qpl,
			      u32 id)
{
	int i;

	if (!qpl)
		return;
	if (!qpl->pages)
		goto free_qpl;
	if (!qpl->page_buses)
		goto free_pages;

	for (i = 0; i < qpl->num_entries; i++)
		gve_free_page(&priv->pdev->dev, qpl->pages[i],
			      qpl->page_buses[i], gve_qpl_dma_dir(priv, id));

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	kvfree(qpl->page_buses);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	kfree(qpl->page_buses);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	qpl->page_buses = NULL;
free_pages:
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	kvfree(qpl->pages);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	kfree(qpl->pages);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	qpl->pages = NULL;
free_qpl:
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	kvfree(qpl);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
	kfree(qpl);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0) */
}

/* Use this to schedule a reset when the device is capable of continuing
 * to handle other requests in its current state. If it is not, do a reset
 * in thread instead.
 */
void gve_schedule_reset(struct gve_priv *priv)
{
	gve_set_do_reset(priv->adapter);
	queue_work(priv->gve_wq, &priv->service_task);
}

static void gve_turndown(struct gve_priv *priv);
static void gve_turnup(struct gve_priv *priv);

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static void gve_unreg_xsk_pool(struct gve_priv *priv, u16 qid)
{
	struct gve_rx_ring *rx;

	if (!priv->rx)
		return;

	rx = &priv->rx[qid];
	rx->xsk_pool = NULL;
	if (xdp_rxq_info_is_reg(&rx->xdp_rxq))
		xdp_rxq_info_unreg_mem_model(&rx->xdp_rxq);

	if (!priv->tx)
		return;
	priv->tx[gve_xdp_tx_queue_id(priv, qid)].xsk_pool = NULL;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_reg_xsk_pool(struct gve_priv *priv, struct net_device *dev,
			    struct xsk_buff_pool *pool, u16 qid)
{
	struct gve_rx_ring *rx;
	u16 tx_qid;
	int err;

	rx = &priv->rx[qid];
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0))
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0))
	err = xdp_rxq_info_reg_mem_model(&rx->xdp_rxq,
					 MEM_TYPE_XSK_BUFF_POOL, pool);
#else /* LINUX_VERSION_CODE >= KERNEL_VERISON(6,14,0) */
	err = xdp_rxq_info_reg_mem_model(&rx->xdp_rxq, MEM_TYPE_XSK_BUFF_POOL,
					 NULL);
	xsk_pool_set_rxq_info(pool, &rx->xdp_rxq);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERISON(6,14,0) */
#else /* LINUX_VERSION_CODE >= KERNEL_VERISON(6,14,0) */
	err = xdp_rxq_info_reg_mem_model(&rx->xdp_rxq, MEM_TYPE_XSK_BUFF_POOL,
					 NULL);
	xsk_pool_set_rxq_info(pool, &rx->xdp_rxq);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERISON(6,14,0) */
	if (err) {
		gve_unreg_xsk_pool(priv, qid);
		return err;
	}

	rx->xsk_pool = pool;

	tx_qid = gve_xdp_tx_queue_id(priv, qid);
	priv->tx[tx_qid].xsk_pool = pool;

	return 0;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

static void gve_unreg_xdp_info(struct gve_priv *priv)
{
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
	int i;

	if (!priv->tx_cfg.num_xdp_queues || !priv->rx)
		return;

	for (i = 0; i < priv->rx_cfg.num_queues; i++) {
		struct gve_rx_ring *rx = &priv->rx[i];

		if (xdp_rxq_info_is_reg(&rx->xdp_rxq))
			xdp_rxq_info_unreg(&rx->xdp_rxq);

		gve_unreg_xsk_pool(priv, i);
	}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static struct xsk_buff_pool *gve_get_xsk_pool(struct gve_priv *priv, int qid)
{
	if (!test_bit(qid, priv->xsk_pools))
		return NULL;

	return xsk_get_pool_from_qid(priv->dev, qid);
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

static int gve_reg_xdp_info(struct gve_priv *priv, struct net_device *dev)
{
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
	struct napi_struct *napi;
	struct gve_rx_ring *rx;
	int err = 0;
	int i;

	if (!priv->tx_cfg.num_xdp_queues)
		return 0;

	for (i = 0; i < priv->rx_cfg.num_queues; i++) {
		struct xsk_buff_pool *xsk_pool;

		rx = &priv->rx[i];
		napi = &priv->ntfy_blocks[rx->ntfy_id].napi;

		err = xdp_rxq_info_reg(&rx->xdp_rxq, dev, i,
				       napi->napi_id);
		if (err)
			goto err;

		xsk_pool = gve_get_xsk_pool(priv, i);
		if (xsk_pool)
			err = gve_reg_xsk_pool(priv, dev, xsk_pool, i);
		else if (gve_is_qpl(priv))
			err = xdp_rxq_info_reg_mem_model(&rx->xdp_rxq,
							 MEM_TYPE_PAGE_SHARED,
							 NULL);
		else {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,7,0)
			err = xdp_rxq_info_reg_mem_model(&rx->xdp_rxq,
							 MEM_TYPE_PAGE_POOL,
							 rx->dqo.page_pool);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,7,0) */
			err = xdp_rxq_info_reg_mem_model(&rx->xdp_rxq,
							 MEM_TYPE_PAGE_ORDER0,
							 NULL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,7,0) */
		}
		if (err)
			goto err;
	}
	return 0;

err:
	gve_unreg_xdp_info(priv);
	return err;
#else /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
	return 0;
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
}

static void gve_drain_page_cache(struct gve_priv *priv)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0)
#if LINUX_VERSION_CODE < KERNEL_VERSION(6,9,0) || RHEL_VERSION_LT(10,0)
	struct page_frag_cache *nc;
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(6,9,0) || RHEL_VERSION_LT(10,0) */
	int i;

	if (!priv->rx)
		return;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6,9,0) || RHEL_VERSION_LT(10,0)
	for (i = 0;i < priv->rx_cfg.num_queues;i++) {
		nc = &priv->rx[i].page_cache;
		if (nc->va) {
			__page_frag_cache_drain(virt_to_page(nc->va),
						nc->pagecnt_bias);
			nc->va = NULL;
		}
	}
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(6,9,0) || RHEL_VERSION_LT(10,0) */
	for (i = 0; i < priv->rx_cfg.num_queues; i++)
		page_frag_cache_drain(&priv->rx[i].page_cache);
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(6,9,0) || RHEL_VERSION_LT(10,0) */
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0) */
}

static void gve_rx_get_curr_alloc_cfg(struct gve_priv *priv,
				      struct gve_rx_alloc_rings_cfg *cfg)
{
	cfg->qcfg_rx = &priv->rx_cfg;
	cfg->qcfg_tx = &priv->tx_cfg;
	cfg->raw_addressing = !gve_is_qpl(priv);
	cfg->enable_header_split = priv->header_split_enabled;
	cfg->ring_size = priv->rx_desc_cnt;
	cfg->pages_per_qpl = priv->rx_pages_per_qpl;
	cfg->packet_buffer_size = priv->rx_cfg.packet_buffer_size;
	cfg->rx = priv->rx;
	cfg->xdp = !!cfg->qcfg_tx->num_xdp_queues;
	cfg->xdp_prog = priv->xdp_prog;
}

void gve_get_curr_alloc_cfgs(struct gve_priv *priv,
			     struct gve_tx_alloc_rings_cfg *tx_alloc_cfg,
			     struct gve_rx_alloc_rings_cfg *rx_alloc_cfg)
{
	gve_tx_get_curr_alloc_cfg(priv, tx_alloc_cfg);
	gve_rx_get_curr_alloc_cfg(priv, rx_alloc_cfg);
}

static void gve_rx_start_ring(struct gve_priv *priv, int i)
{
	if (gve_is_gqi(priv))
		gve_rx_start_ring_gqi(priv, i);
	else
		gve_rx_start_ring_dqo(priv, i);
}

static void gve_rx_start_rings(struct gve_priv *priv, int num_rings)
{
	int i;

	for (i = 0; i < num_rings; i++)
		gve_rx_start_ring(priv, i);
}

static void gve_rx_stop_ring(struct gve_priv *priv, int i)
{
	if (gve_is_gqi(priv))
		gve_rx_stop_ring_gqi(priv, i);
	else
		gve_rx_stop_ring_dqo(priv, i);
}

static void gve_rx_stop_rings(struct gve_priv *priv, int num_rings)
{
	int i;

	if (!priv->rx)
		return;

	for (i = 0; i < num_rings; i++)
		gve_rx_stop_ring(priv, i);
}

static void gve_queues_mem_remove(struct gve_priv *priv)
{
	struct gve_tx_alloc_rings_cfg tx_alloc_cfg = {0};
	struct gve_rx_alloc_rings_cfg rx_alloc_cfg = {0};

	gve_get_curr_alloc_cfgs(priv, &tx_alloc_cfg, &rx_alloc_cfg);
	gve_queues_mem_free(priv, &tx_alloc_cfg, &rx_alloc_cfg);
	priv->tx = NULL;
	priv->rx = NULL;
}

static void gve_turnup_and_check_status(struct gve_priv *priv)
{
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;

	gve_turnup(priv);
	if (ops->report_link_status)
		ops->report_link_status(priv->adapter);
	gve_handle_link_status(priv);
}

/* The passed-in queue memory is stored into priv and the queues are made live.
 * No memory is allocated. Passed-in memory is freed on errors.
 */
static int gve_queues_start(struct gve_priv *priv,
			    struct gve_tx_alloc_rings_cfg *tx_alloc_cfg,
			    struct gve_rx_alloc_rings_cfg *rx_alloc_cfg)
{
	struct net_device *dev = priv->dev;
	int err;

	/* Record new resources into priv */
	priv->tx = tx_alloc_cfg->tx;
	priv->rx = rx_alloc_cfg->rx;

	/* Record new configs into priv */
	priv->tx_cfg = *tx_alloc_cfg->qcfg;
	priv->tx_cfg.num_xdp_queues = tx_alloc_cfg->num_xdp_rings;
	WRITE_ONCE(priv->xdp_prog, rx_alloc_cfg->xdp_prog);
	priv->rx_cfg = *rx_alloc_cfg->qcfg_rx;
	priv->tx_desc_cnt = tx_alloc_cfg->ring_size;
	priv->rx_desc_cnt = rx_alloc_cfg->ring_size;
	priv->tx_pages_per_qpl = tx_alloc_cfg->pages_per_qpl;
	priv->rx_pages_per_qpl = rx_alloc_cfg->pages_per_qpl;

	gve_tx_start_rings(priv, gve_num_tx_queues(priv));
	gve_rx_start_rings(priv, rx_alloc_cfg->qcfg_rx->num_queues);
	gve_init_sync_stats(priv);

	err = netif_set_real_num_tx_queues(dev, priv->tx_cfg.num_queues);
	if (err)
		goto stop_and_free_rings;
	err = netif_set_real_num_rx_queues(dev, priv->rx_cfg.num_queues);
	if (err)
		goto stop_and_free_rings;

	err = gve_reg_xdp_info(priv, dev);
	if (err)
		goto stop_and_free_rings;

	if (rx_alloc_cfg->reset_rss) {
		err = gve_init_rss_config(priv, priv->rx_cfg.num_queues);
		if (err)
			goto reset;
	}

	err = gve_register_qpls(priv);
	if (err)
		goto reset;

	priv->header_split_enabled = rx_alloc_cfg->enable_header_split;
	priv->rx_cfg.packet_buffer_size = rx_alloc_cfg->packet_buffer_size;

	err = gve_create_rings(priv);
	if (err)
		goto reset;

	gve_set_device_rings_ok(priv->adapter);

	if (gve_get_report_stats(priv))
		mod_timer(&priv->stats_report_timer,
			  round_jiffies(jiffies +
				msecs_to_jiffies(priv->stats_report_timer_period)));

	//gve_turnup(priv);
	gve_turnup_and_check_status(priv);
	if (!priv->adapter->mailbox_mode)
		queue_work(priv->gve_wq, &priv->service_task);
	priv->interface_up_cnt++;
	return 0;

reset:
	WARN(gve_reset(priv), "Failed to reset");
	/* return the original error */
	return err;
stop_and_free_rings:
	gve_tx_stop_rings(priv, gve_num_tx_queues(priv));
	gve_rx_stop_rings(priv, priv->rx_cfg.num_queues);
	gve_queues_mem_remove(priv);
	return err;
}

void gve_handle_link_status(struct gve_priv *priv)
{
	if (!gve_get_napi_enabled(priv->adapter))
		return;

	if (priv->link_up == netif_carrier_ok(priv->dev))
		return;

	if (priv->link_up) {
		netdev_info(priv->dev, "Device link is up.\n");
		netif_carrier_on(priv->dev);
	} else {
		netdev_info(priv->dev, "Device link is down.\n");
		netif_carrier_off(priv->dev);
	}
}

static int gve_open(struct net_device *dev)
{
	struct gve_tx_alloc_rings_cfg tx_alloc_cfg = {0};
	struct gve_rx_alloc_rings_cfg rx_alloc_cfg = {0};
	struct gve_priv *priv = netdev_priv(dev);
	int err;

	gve_get_curr_alloc_cfgs(priv, &tx_alloc_cfg, &rx_alloc_cfg);

	err = gve_queues_mem_alloc(priv, &tx_alloc_cfg, &rx_alloc_cfg);
	if (err)
		return err;

	/* No need to free on error: ownership of resources is lost after
	 * calling gve_queues_start.
	 */
	err = gve_queues_start(priv, &tx_alloc_cfg, &rx_alloc_cfg);
	if (err)
		return err;

	gve_handle_link_status(priv);
	dev_info(&priv->pdev->dev, "returning successfull from %s\n", __func__);
	return 0;
}

static void gve_queues_stop(struct gve_priv *priv)
{
	gve_turndown(priv);

	gve_unreg_xdp_info(priv);
	gve_drain_page_cache(priv);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,15,0)
	timer_delete_sync(&priv->stats_report_timer);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,15,0) */
	del_timer_sync(&priv->stats_report_timer);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,15,0) */

	gve_tx_stop_rings(priv, gve_num_tx_queues(priv));
	gve_rx_stop_rings(priv, priv->rx_cfg.num_queues);
}

static int gve_close(struct net_device *dev)
{
	struct gve_priv *priv = netdev_priv(dev);
	const struct gve_ctrl_ops *ops;
	int err;

	ops = priv->adapter->ctrl_ops;

	gve_queues_stop(priv);

	/* Surrender to reset if the queue destroying adminq cmds fail. Reset
	 * will not re-enable the interface.
	 */
	if (gve_get_device_rings_ok(priv->adapter)) {
		if (ops->destroy_queues) {
			err = ops->destroy_queues(priv->adapter);
			if (err)
				goto reset;
		}
		err = gve_unregister_qpls(priv);
		if (err)
			goto reset;
		gve_clear_device_rings_ok(priv->adapter);
	}

	gve_queues_mem_remove(priv);
	priv->interface_down_cnt++;
	return 0;

reset:
	WARN(gve_reset(priv), "Failed to reset");
	return err;
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_configure_rings_xdp(struct gve_priv *priv,
				   struct bpf_prog *xdp_prog)
{
	struct gve_tx_alloc_rings_cfg tx_alloc_cfg = {0};
	struct gve_rx_alloc_rings_cfg rx_alloc_cfg = {0};

	gve_get_curr_alloc_cfgs(priv, &tx_alloc_cfg, &rx_alloc_cfg);
	tx_alloc_cfg.num_xdp_rings = xdp_prog ? priv->rx_cfg.num_queues : 0;

	rx_alloc_cfg.xdp = !!xdp_prog;
	rx_alloc_cfg.xdp_prog = xdp_prog;
	return gve_adjust_config(priv, &tx_alloc_cfg, &rx_alloc_cfg);
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_set_xdp(struct gve_priv *priv, struct bpf_prog *prog,
		       struct netlink_ext_ack *extack)
{
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
	struct bpf_prog *old_prog;
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
	u16 old_num_xdp_queues;
	int err = 0;

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3,20,0)
	old_prog = READ_ONCE(priv->xdp_prog);
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(3,20,0) */
	old_prog = ACCESS_ONCE(priv->xdp_prog);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(3,20,0) */
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
	if (!netif_running(priv->dev)) {
		WRITE_ONCE(priv->xdp_prog, prog);
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0))
		if (old_prog)
			bpf_prog_put(old_prog);
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) */

		/* Update priv XDP queue configuration */
		priv->tx_cfg.num_xdp_queues = priv->xdp_prog ?
			priv->rx_cfg.num_queues : 0;
		return 0;
	}

	old_num_xdp_queues = priv->tx_cfg.num_xdp_queues;
	if (!old_prog && prog)
		err = gve_configure_rings_xdp(priv, prog);
	else if (old_prog && !prog)
		err = gve_configure_rings_xdp(priv, NULL);
	else
		WRITE_ONCE(priv->xdp_prog, prog);

	if (err) {
		if (priv->xdp_prog != old_prog) {
			WRITE_ONCE(priv->xdp_prog, old_prog);
			priv->tx_cfg.num_xdp_queues = old_num_xdp_queues;
		}
		goto out;
	}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0))
	if (old_prog)
		bpf_prog_put(old_prog);
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) */

out:
	if (priv->adapter->ctrl_ops->report_link_status)
		priv->adapter->ctrl_ops->report_link_status(priv->adapter);
	gve_handle_link_status(priv);
	return err;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_xdp_xmit(struct net_device *dev, int n,
			struct xdp_frame **frames, u32 flags)
{
	struct gve_priv *priv = netdev_priv(dev);

	if (priv->queue_format == GVE_GQI_QPL_FORMAT)
		return gve_xdp_xmit_gqi(dev, n, frames, flags);
	else if (priv->queue_format == GVE_DQO_RDA_FORMAT)
		return gve_xdp_xmit_dqo(dev, n, frames, flags);

	return -EOPNOTSUPP;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_xsk_pool_enable(struct net_device *dev,
			       struct xsk_buff_pool *pool,
			       u16 qid)
{
	struct gve_priv *priv = netdev_priv(dev);
	int err;

	if (qid >= priv->rx_cfg.num_queues) {
		dev_err(&priv->pdev->dev, "xsk pool invalid qid %d", qid);
		return -EINVAL;
	}
	if (xsk_pool_get_rx_frame_size(pool) <
	     priv->dev->max_mtu + sizeof(struct ethhdr)) {
		dev_err(&priv->pdev->dev, "xsk pool frame_len too small");
		return -EINVAL;
	}

	err = xsk_pool_dma_map(pool, &priv->pdev->dev,
			       DMA_ATTR_SKIP_CPU_SYNC | DMA_ATTR_WEAK_ORDERING);
	if (err)
		return err;

	set_bit(qid, priv->xsk_pools);

	/* If XDP prog is not installed or interface is down, return. */
	if (!priv->xdp_prog || !netif_running(dev))
		return 0;

	if (gve_is_qpl(priv)) {
		err = gve_reg_xsk_pool(priv, dev, pool, qid);
		if (err)
			goto err_xsk_pool_dma_mapped;
	} else {
		/* Stop and start RDA queues to repost buffers. */
		err = gve_configure_rings_xdp(priv, priv->xdp_prog);
		if (err)
			goto err_xsk_pool_dma_mapped;
	}
	return 0;

err_xsk_pool_dma_mapped:
	clear_bit(qid, priv->xsk_pools);
	xsk_pool_dma_unmap(pool,
			   DMA_ATTR_SKIP_CPU_SYNC |
			   DMA_ATTR_WEAK_ORDERING);
	return err;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_xsk_pool_disable(struct net_device *dev,
				u16 qid)
{
	struct gve_priv *priv = netdev_priv(dev);
	struct napi_struct *napi_rx;
	struct napi_struct *napi_tx;
	struct xsk_buff_pool *pool;
	int err = 0;
	int tx_qid;

	if (qid >= priv->rx_cfg.num_queues) {
		err = -EINVAL;
		goto unmap_and_return;
	}

	clear_bit(qid, priv->xsk_pools);

	if (!netif_running(dev) || !priv->tx_cfg.num_xdp_queues)
		goto unmap_and_return;

	/* Stop and start RDA queues to repost buffers. */
	if (!gve_is_qpl(priv) && priv->xdp_prog) {
		err = gve_configure_rings_xdp(priv, priv->xdp_prog);
		if (err)
			goto unmap_and_return;
	}

	napi_rx = &priv->ntfy_blocks[priv->rx[qid].ntfy_id].napi;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) || RHEL_VERSION_GTE(10,2)
	napi_disable_locked(napi_rx);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) */
	napi_disable(napi_rx);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) */
 /* make sure current rx poll is done */

	tx_qid = gve_xdp_tx_queue_id(priv, qid);
	napi_tx = &priv->ntfy_blocks[priv->tx[tx_qid].ntfy_id].napi;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) || RHEL_VERSION_GTE(10,2)
	napi_disable_locked(napi_tx);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) */
	napi_disable(napi_tx);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) */
 /* make sure current tx poll is done */

	gve_unreg_xsk_pool(priv, qid);
	smp_mb(); /* Make sure it is visible to the workers on datapath */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) || RHEL_VERSION_GTE(10,2)
	napi_enable_locked(napi_rx);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) */
	napi_enable(napi_rx);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) || RHEL_VERSION_GTE(10,2)
	napi_enable_locked(napi_tx);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) */
	napi_enable(napi_tx);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) */
	if (gve_is_gqi(priv)) {
		if (gve_rx_work_pending(&priv->rx[qid]))
			napi_schedule(napi_rx);

		if (gve_tx_clean_pending(priv, &priv->tx[tx_qid]))
			napi_schedule(napi_tx);
	}

unmap_and_return:
	pool = xsk_get_pool_from_qid(dev, qid);
	if (pool)
		xsk_pool_dma_unmap(pool,
				   DMA_ATTR_SKIP_CPU_SYNC |
				   DMA_ATTR_WEAK_ORDERING);

	return err;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_xsk_wakeup(struct net_device *dev, u32 queue_id, u32 flags)
{
	struct gve_priv *priv = netdev_priv(dev);
	struct napi_struct *napi;

	if (!gve_get_napi_enabled(priv->adapter))
		return -ENETDOWN;

	if (queue_id >= priv->rx_cfg.num_queues || !priv->xdp_prog)
		return -EINVAL;

	napi = &priv->ntfy_blocks[gve_rx_idx_to_ntfy(priv, queue_id)].napi;
	if (!napi_if_scheduled_mark_missed(napi)) {
		/* Call local_bh_enable to trigger SoftIRQ processing */
		local_bh_disable();
		napi_schedule(napi);
		local_bh_enable();
	}

	return 0;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

static int gve_verify_xdp_configuration(struct net_device *dev,
					struct netlink_ext_ack *extack)
{
	struct gve_priv *priv = netdev_priv(dev);
	u16 max_xdp_mtu;

	if (dev->features & NETIF_F_GRO_HW) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
		NL_SET_ERR_MSG_MOD(extack,
				   "XDP is not supported when HW-GRO is on.");
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,12,0) */
		return -EOPNOTSUPP;
	}

	if (priv->header_split_enabled) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
		NL_SET_ERR_MSG_MOD(extack,
				   "XDP is not supported when header-data split is enabled.");
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,12,0) */
		return -EOPNOTSUPP;
	}

	if (priv->rx_cfg.packet_buffer_size != SZ_2K) {
		netdev_warn(dev,
			    "XDP is not supported for Rx buf len %d. Set Rx buf len to %d before using XDP.\n",
			    priv->rx_cfg.packet_buffer_size, SZ_2K);
		return -EOPNOTSUPP;
	}

	max_xdp_mtu = priv->rx_cfg.packet_buffer_size - sizeof(struct ethhdr);
	if (priv->queue_format == GVE_GQI_QPL_FORMAT)
		max_xdp_mtu -= GVE_RX_PAD;

	if (dev->mtu > max_xdp_mtu) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,2,0)
		NL_SET_ERR_MSG_FMT_MOD(extack,
				       "XDP is not supported for mtu %d.",
				       dev->mtu);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,2,0) */
		return -EOPNOTSUPP;
	}

	if (priv->rx_cfg.num_queues != priv->tx_cfg.num_queues ||
	    (2 * priv->tx_cfg.num_queues > priv->tx_cfg.max_queues)) {
		netdev_warn(dev,
			    "XDP load failed: The number of configured RX queues %d should be equal to the number of configured TX queues %d and the number of configured RX/TX queues should be less than or equal to half the maximum number of RX/TX queues %d.",
			    priv->rx_cfg.num_queues, priv->tx_cfg.num_queues,
			    priv->tx_cfg.max_queues);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
		NL_SET_ERR_MSG_MOD(extack,
				   "XDP load failed: The number of configured RX queues should be equal to the number of configured TX queues and the number of configured RX/TX queues should be less than or equal to half the maximum number of RX/TX queues");
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,12,0) */
		return -EINVAL;
	}
	return 0;
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_xdp(struct net_device *dev, struct netdev_bpf *xdp)
{
	struct gve_priv *priv = netdev_priv(dev);
	int err;

	err = gve_verify_xdp_configuration(dev, xdp->extack);
	if (err)
		return err;
	switch (xdp->command) {
	case XDP_SETUP_PROG:
		return gve_set_xdp(priv, xdp->prog, xdp->extack);
	case XDP_SETUP_XSK_POOL:
		if (xdp->xsk.pool)
			return gve_xsk_pool_enable(dev, xdp->xsk.pool, xdp->xsk.queue_id);
		else
			return gve_xsk_pool_disable(dev, xdp->xsk.queue_id);
	default:
		return -EINVAL;
	}
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0) || RHEL_VERSION_GTE(9,5))
int gve_init_rss_config(struct gve_priv *priv, u16 num_queues)
{
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;
	struct gve_rss_config *rss_config = &priv->rss_config;
	struct ethtool_rxfh_param rxfh = {0};
	u16 i;

	if (!priv->cache_rss_config)
		return 0;

	if (!ops->configure_rss)
		return -ENOENT;

	for (i = 0; i < priv->rss_lut_size; i++)
		rss_config->hash_lut[i] =
			ethtool_rxfh_indir_default(i, num_queues);

	netdev_rss_key_fill(rss_config->hash_key, priv->rss_key_size);

	rxfh.hfunc = ETH_RSS_HASH_TOP;

	return ops->configure_rss(priv->adapter, &rxfh);
}
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0) || RHEL_VERSION_GTE(9,5) */
int gve_init_rss_config(struct gve_priv *priv, u16 num_queues) {
	struct gve_rss_config *rss_config = &priv->rss_config;
	u16 i;

	if (!priv->cache_rss_config)
		return 0;

	for(i = 0;i < priv->rss_lut_size;i++)
		rss_config->hash_lut[i] = i % num_queues;

	netdev_rss_key_fill(rss_config->hash_key, priv->rss_key_size);

	return gve_adminq_configure_rss(priv, NULL, NULL, ETH_RSS_HASH_TOP);
}
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0) || RHEL_VERSION_GTE(9,5) */

int gve_flow_rules_reset(struct gve_priv *priv)
{
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;
	int err;

	if (!priv->max_flow_rules || !ops->reset_flow_rules)
		return 0;

	err = ops->reset_flow_rules(priv->adapter);
	if (!err && priv->flow_rules_bitmap)
		bitmap_zero(priv->flow_rules_bitmap, priv->max_flow_rules);

	return err;
}

int gve_adjust_config(struct gve_priv *priv,
		      struct gve_tx_alloc_rings_cfg *tx_alloc_cfg,
		      struct gve_rx_alloc_rings_cfg *rx_alloc_cfg)
{
	int err;

	/* Allocate resources for the new configuration */
	err = gve_queues_mem_alloc(priv, tx_alloc_cfg, rx_alloc_cfg);
	if (err) {
		netif_err(priv, drv, priv->dev,
			  "Adjust config failed to alloc new queues");
		return err;
	}

	/* Teardown the device and free existing resources */
	err = gve_close(priv->dev);
	if (err) {
		netif_err(priv, drv, priv->dev,
			  "Adjust config failed to close old queues");
		gve_queues_mem_free(priv, tx_alloc_cfg, rx_alloc_cfg);
		return err;
	}

	/* Bring the device back up again with the new resources. */
	err = gve_queues_start(priv, tx_alloc_cfg, rx_alloc_cfg);
	if (err) {
		netif_err(priv, drv, priv->dev,
			  "Adjust config failed to start new queues, !!! DISABLING ALL QUEUES !!!\n");
		/* No need to free on error: ownership of resources is lost after
		 * calling gve_queues_start.
		 */
		gve_turndown(priv);
		return err;
	}

	return 0;
}

int gve_adjust_queues(struct gve_priv *priv,
		      struct gve_rx_queue_config new_rx_config,
		      struct gve_tx_queue_config new_tx_config,
		      bool reset_rss)
{
	struct gve_tx_alloc_rings_cfg tx_alloc_cfg = {0};
	struct gve_rx_alloc_rings_cfg rx_alloc_cfg = {0};
	int err;

	gve_get_curr_alloc_cfgs(priv, &tx_alloc_cfg, &rx_alloc_cfg);

	/* Relay the new config from ethtool */
	tx_alloc_cfg.qcfg = &new_tx_config;
	rx_alloc_cfg.qcfg_tx = &new_tx_config;
	rx_alloc_cfg.qcfg_rx = &new_rx_config;
	rx_alloc_cfg.reset_rss = reset_rss;

	if (netif_running(priv->dev)) {
		err = gve_adjust_config(priv, &tx_alloc_cfg, &rx_alloc_cfg);
		return err;
	}
	/* Set the config for the next up. */
	if (reset_rss) {
		err = gve_init_rss_config(priv, new_rx_config.num_queues);
		if (err)
			return err;
	}
	priv->tx_cfg = new_tx_config;
	priv->rx_cfg = new_rx_config;

	return 0;
}

static void gve_turndown(struct gve_priv *priv)
{
	int idx;

	if (netif_carrier_ok(priv->dev))
		netif_carrier_off(priv->dev);

	if (!gve_get_napi_enabled(priv->adapter))
		return;

	/* Disable napi to prevent more work from coming in */
	for (idx = 0; idx < gve_num_tx_queues(priv); idx++) {
		int ntfy_idx = gve_tx_idx_to_ntfy(priv, idx);
		struct gve_notify_block *block = &priv->ntfy_blocks[ntfy_idx];

		if (!gve_tx_was_added_to_block(priv, idx))
			continue;

		if (idx < priv->tx_cfg.num_queues) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0)
			netif_queue_set_napi(priv->dev, idx,
					     NETDEV_QUEUE_TYPE_TX, NULL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0) */
		}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) || RHEL_VERSION_GTE(10,2)
		napi_disable_locked(&block->napi);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
		napi_disable(&block->napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
	}
	for (idx = 0; idx < priv->rx_cfg.num_queues; idx++) {
		int ntfy_idx = gve_rx_idx_to_ntfy(priv, idx);
		struct gve_notify_block *block = &priv->ntfy_blocks[ntfy_idx];

		if (!gve_rx_was_added_to_block(priv, idx))
			continue;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0)
		netif_queue_set_napi(priv->dev, idx, NETDEV_QUEUE_TYPE_RX,
				     NULL);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0) */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) || RHEL_VERSION_GTE(10,2)
		napi_disable_locked(&block->napi);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
		napi_disable(&block->napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
	}

	/* Stop tx queues */
	netif_tx_disable(priv->dev);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) || RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(10,2)
	xdp_features_clear_redirect_target_locked(priv->dev);
#elif (LINUX_VERSION_CODE >= KERNEL_VERSION(6,3,0)) || RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(9,4)
	xdp_features_clear_redirect_target(priv->dev);
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,3,0)) || RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(9,4) */

	gve_clear_napi_enabled(priv->adapter);
	gve_clear_report_stats(priv);

	/* Make sure that all traffic is finished processing. */
	synchronize_net();
}

static void gve_turnup(struct gve_priv *priv)
{
	int idx;

	/* Start the tx queues */
	netif_tx_start_all_queues(priv->dev);

	/* Enable napi and unmask interrupts for all queues */
	for (idx = 0; idx < gve_num_tx_queues(priv); idx++) {
		int ntfy_idx = gve_tx_idx_to_ntfy(priv, idx);
		struct gve_notify_block *block = &priv->ntfy_blocks[ntfy_idx];

		if (!gve_tx_was_added_to_block(priv, idx))
			continue;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) || RHEL_VERSION_GTE(10,2)
		napi_enable_locked(&block->napi);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
		napi_enable(&block->napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */

		if (idx < priv->tx_cfg.num_queues) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0)
			netif_queue_set_napi(priv->dev, idx,
					     NETDEV_QUEUE_TYPE_TX,
					     &block->napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0) */
		}

		if (gve_is_gqi(priv)) {
			iowrite32be(0, gve_irq_doorbell(priv, block));
		} else {
			gve_set_itr_coalesce_usecs_dqo(priv, block,
						       priv->tx_coalesce_usecs);
		}

		/* Any descs written by the NIC before this barrier will be
		 * handled by the one-off napi schedule below. Whereas any
		 * descs after the barrier will generate interrupts.
		 */
		mb();
		napi_schedule(&block->napi);
	}
	for (idx = 0; idx < priv->rx_cfg.num_queues; idx++) {
		int ntfy_idx = gve_rx_idx_to_ntfy(priv, idx);
		struct gve_notify_block *block = &priv->ntfy_blocks[ntfy_idx];

		if (!gve_rx_was_added_to_block(priv, idx))
			continue;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) || RHEL_VERSION_GTE(10,2)
		napi_enable_locked(&block->napi);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
		napi_enable(&block->napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0)
		netif_queue_set_napi(priv->dev, idx, NETDEV_QUEUE_TYPE_RX,
				     &block->napi);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0) */

		if (gve_is_gqi(priv)) {
			iowrite32be(0, gve_irq_doorbell(priv, block));
		} else {
			gve_set_itr_coalesce_usecs_dqo(priv, block,
						       priv->rx_coalesce_usecs);
		}

		/* Any descs written by the NIC before this barrier will be
		 * handled by the one-off napi schedule below. Whereas any
		 * descs after the barrier will generate interrupts.
		 */
		mb();
		napi_schedule(&block->napi);
	}

	if (priv->tx_cfg.num_xdp_queues && gve_supports_xdp_xmit(priv)) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0) || RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(10,2)
		xdp_features_set_redirect_target_locked(priv->dev, false);
#elif (LINUX_VERSION_CODE >= KERNEL_VERSION(6,3,0)) || RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(9,4)
		xdp_features_set_redirect_target(priv->dev, false);
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,3,0)) || RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(9,4) */
	}

	gve_set_napi_enabled(priv->adapter);
}

static struct gve_notify_block *gve_get_tx_notify_block(struct gve_priv *priv,
							unsigned int txqueue)
{
	u32 ntfy_idx;

	if (txqueue > priv->tx_cfg.num_queues)
		return NULL;

	ntfy_idx = gve_tx_idx_to_ntfy(priv, txqueue);
	if (ntfy_idx >= priv->num_ntfy_blks)
		return NULL;

	return &priv->ntfy_blocks[ntfy_idx];
}

static bool gve_tx_timeout_try_q_kick(struct gve_priv *priv,
				      unsigned int txqueue)
{
	struct gve_notify_block *block;
	u32 current_time;

	block = gve_get_tx_notify_block(priv, txqueue);

	if (!block)
		return false;

	current_time = jiffies_to_msecs(jiffies);
	if (block->tx->last_kick_msec + MIN_TX_TIMEOUT_GAP > current_time)
		return false;

	netdev_info(priv->dev, "Kicking queue %d", txqueue);
	napi_schedule(&block->napi);
	block->tx->last_kick_msec = current_time;
	return true;
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,6,0) || RHEL_VERSION_GTE(8, 3) || UBUNTU_VERSION_CODE >= UBUNTU_VERSION(5,4,0,1071) || defined(KUNIT_KERNEL))
static void gve_tx_timeout(struct net_device *dev, unsigned int txqueue)
{
	struct gve_notify_block *block;
	struct gve_priv *priv;

	netdev_info(dev, "Timeout on tx queue, %d", txqueue);
	priv = netdev_priv(dev);

	if (!gve_tx_timeout_try_q_kick(priv, txqueue))
		gve_schedule_reset(priv);

	block = gve_get_tx_notify_block(priv, txqueue);
	if (block)
		block->tx->queue_timeout++;
	priv->tx_timeo_cnt++;
}
#else /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,6,0) || RHEL_VERSION_GTE(8, 3) || UBUNTU_VERSION_CODE >= UBUNTU_VERSION(5,4,0,1071) || defined(KUNIT_KERNEL)) */
static void
backport_gve_tx_timeout(struct net_device *dev) {
	struct gve_priv *priv = netdev_priv(dev);
	gve_schedule_reset(priv);
	priv->tx_timeo_cnt++;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,6,0) || RHEL_VERSION_GTE(8, 3) || UBUNTU_VERSION_CODE >= UBUNTU_VERSION(5,4,0,1071) || defined(KUNIT_KERNEL)) */

#if (LINUX_VERSION_CODE < KERNEL_VERSION(6,8,0))
int gve_set_buffer_size_config(struct gve_priv *priv, bool enable_hdr_split,
			       int new_pkt_buf_size) {
	struct gve_tx_alloc_rings_cfg tx_alloc_cfg = { 0 };
	struct gve_rx_alloc_rings_cfg rx_alloc_cfg = { 0 };
	int err = 0;

	gve_get_curr_alloc_cfgs(priv, &tx_alloc_cfg, &rx_alloc_cfg);

	rx_alloc_cfg.enable_header_split = enable_hdr_split;
	rx_alloc_cfg.packet_buffer_size = new_pkt_buf_size;

	if (netif_running(priv->dev)) {
		err = gve_adjust_config(priv, &tx_alloc_cfg, &rx_alloc_cfg);
	}
	return err;
}
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(6,8,0) */

/* Header split is only supported on DQ RDA queue format. If XDP is enabled,
 * header split is not allowed.
 */
bool gve_header_split_supported(const struct gve_priv *priv)
{
	return priv->header_buf_size &&
		priv->queue_format == GVE_DQO_RDA_FORMAT && !priv->xdp_prog;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5,17,0) || RHEL_VERSION_GTE(8, 7)
int gve_set_rx_buf_len_config(struct gve_priv *priv, u32 rx_buf_len,
			      struct netlink_ext_ack *extack,
			      struct gve_rx_alloc_rings_cfg *rx_alloc_cfg)
{
	u32 old_rx_buf_len = rx_alloc_cfg->packet_buffer_size;

	if (rx_buf_len == old_rx_buf_len)
		return 0;

	if (!gve_is_dqo(priv)) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
		NL_SET_ERR_MSG_MOD(extack,
				   "Modifying Rx buf len is only supported with DQO format");
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,12,0) */
		return -EOPNOTSUPP;
	}

	if (priv->xdp_prog && rx_buf_len != SZ_2K) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
		NL_SET_ERR_MSG_MOD(extack,
				   "Rx buf len can only be 2048 when XDP is on");
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,12,0) */
		return -EINVAL;
	}

	if (rx_buf_len > priv->max_rx_buffer_size) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,2,0)
		NL_SET_ERR_MSG_FMT_MOD(extack,
				       "Rx buf len exceeds the max supported value of %u",
				       priv->max_rx_buffer_size);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,2,0) */
		return -EINVAL;
	}

	if (rx_buf_len != SZ_2K && rx_buf_len != SZ_4K) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
		NL_SET_ERR_MSG_MOD(extack,
				   "Rx buf len can only be 2048 or 4096");
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,12,0) */
		return -EINVAL;
	}
	rx_alloc_cfg->packet_buffer_size = rx_buf_len;

	return 0;
}
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(5,17,0) || RHEL_VERSION_GTE(8, 7) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0))
int gve_set_hsplit_config(struct gve_priv *priv, u8 tcp_data_split,
			  struct gve_rx_alloc_rings_cfg *rx_alloc_cfg)
{
	bool enable_hdr_split;

	if (tcp_data_split == ETHTOOL_TCP_DATA_SPLIT_UNKNOWN)
		return 0;

	if (!gve_header_split_supported(priv)) {
		dev_err(&priv->pdev->dev, "Header-split not supported\n");
		return -EOPNOTSUPP;
	}

	if (tcp_data_split == ETHTOOL_TCP_DATA_SPLIT_ENABLED)
		enable_hdr_split = true;
	else
		enable_hdr_split = false;

	if (enable_hdr_split == priv->header_split_enabled)
		return 0;

	rx_alloc_cfg->enable_header_split = enable_hdr_split;

	return 0;
}
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0) */

static int gve_set_features(struct net_device *netdev,
			    netdev_features_t features)
{
	const netdev_features_t orig_features = netdev->features;
	struct gve_tx_alloc_rings_cfg tx_alloc_cfg = {0};
	struct gve_rx_alloc_rings_cfg rx_alloc_cfg = {0};
	struct gve_priv *priv = netdev_priv(netdev);
	int err;

	gve_get_curr_alloc_cfgs(priv, &tx_alloc_cfg, &rx_alloc_cfg);

	if ((netdev->features & NETIF_F_GRO_HW) !=
	    (features & NETIF_F_GRO_HW)) {
		netdev->features ^= NETIF_F_GRO_HW;
		if (priv->xdp_prog && (netdev->features & NETIF_F_GRO_HW)) {
			netdev_warn(netdev,
				    "HW-GRO is not supported when XDP is on.");
			err = -EOPNOTSUPP;
			goto revert_features;
		}
		if (netif_running(netdev)) {
			err = gve_adjust_config(priv, &tx_alloc_cfg, &rx_alloc_cfg);
			if (err)
				goto revert_features;
		}
	}
	if ((netdev->features & NETIF_F_NTUPLE) && !(features & NETIF_F_NTUPLE)) {
		err = gve_flow_rules_reset(priv);
		if (err)
			goto revert_features;
	}

	return 0;

revert_features:
	netdev->features = orig_features;
	return err;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,6,0)
static int gve_get_ts_config(struct net_device *dev,
			     struct kernel_hwtstamp_config *kernel_config)
{
	struct gve_priv *priv = netdev_priv(dev);

	*kernel_config = priv->ts_config;
	return 0;
}
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,6,0) */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6,6,0)
static int backport_gve_get_ts_config(struct net_device *dev,
				      struct ifreq *ifr) {
	struct gve_priv *priv = netdev_priv(dev);
	struct hwtstamp_config cfg;
	memcpy(&cfg, &priv->ts_config, sizeof(cfg));
	if (copy_to_user(ifr->ifr_data, &cfg, sizeof(cfg)))
		return -EFAULT;

	return 0;
}
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(6,6,0) */

static int gve_set_ts_config(struct net_device *dev,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,6,0)
			     struct kernel_hwtstamp_config *kernel_config,
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(6,6,0) */
			     struct hwtstamp_config *kernel_config,
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(6,6,0) */
			     struct netlink_ext_ack *extack)
{
	struct gve_priv *priv = netdev_priv(dev);
	int err;

	if (kernel_config->tx_type != HWTSTAMP_TX_OFF) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
		NL_SET_ERR_MSG_MOD(extack, "TX timestamping is not supported");
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,12,0) */
		return -ERANGE;
	}

	if (kernel_config->rx_filter != HWTSTAMP_FILTER_NONE) {
		if (!gve_is_clock_enabled(priv)) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
			NL_SET_ERR_MSG_MOD(extack,
					   "RX timestamping is not supported");
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,12,0) */
			kernel_config->rx_filter = HWTSTAMP_FILTER_NONE;
			return -EOPNOTSUPP;
		}

		err = gve_ptp_start_periodic(priv);
		if (err) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,12,0)
			NL_SET_ERR_MSG_MOD(extack,
					   "Failed to start periodic clock readings");
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,12,0) */
			kernel_config->rx_filter = HWTSTAMP_FILTER_NONE;
			return err;
		}

		kernel_config->rx_filter = HWTSTAMP_FILTER_ALL;
	} else {
		gve_ptp_stop_periodic(priv);
	}

	priv->ts_config.rx_filter = kernel_config->rx_filter;

	return 0;
}
#if LINUX_VERSION_CODE < KERNEL_VERSION(6,6,0)
static int backport_gve_set_ts_config(struct net_device *dev,
				      struct ifreq *ifr) {
	struct hwtstamp_config cfg;
	int ret;
	if (copy_from_user(&cfg, ifr->ifr_data, sizeof(cfg)))
		return -EFAULT;

	ret = gve_set_ts_config(dev, &cfg, NULL);
	if (ret)
		return ret;

	if (copy_to_user(ifr->ifr_data, &cfg, sizeof(cfg)))
		return -EFAULT;

	return ret;
}
static int gve_eth_ioctl(struct net_device *dev, struct ifreq *ifr, int cmd) {
	switch (cmd) {
	case SIOCSHWTSTAMP:  return backport_gve_set_ts_config(dev, ifr);
	case SIOCGHWTSTAMP:  return backport_gve_get_ts_config(dev, ifr);
default:  return -EINVAL;
	}
}
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(6,6,0) */

#if (LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0))
int gve_change_mtu(struct net_device *dev, int new_mtu) {
	struct gve_priv *priv = netdev_priv(dev);

	if (new_mtu < ETH_MIN_MTU || new_mtu > priv->max_mtu)
		return -EINVAL;
	dev->mtu = new_mtu;
	return 0;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0)) */

static const struct net_device_ops gve_netdev_ops = {
#if (LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0))
#if RHEL_VERSION_GTE(7, 5) && RHEL_VERSION_LT(8, 0)
	.ndo_change_mtu_rh74 = gve_change_mtu,
#else /* RHEL_VERSION_LT(7, 5) || RHEL_VERSION_GTE(8, 0) */
	
	.ndo_change_mtu = gve_change_mtu,
#endif /* RHEL_VERSION_GTE(7, 5) && RHEL_VERSION_LT(8, 0) */
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0)) */
	
	.ndo_start_xmit		=	gve_start_xmit,
	.ndo_features_check	=	gve_features_check,
	.ndo_open		=	gve_open,
	.ndo_stop		=	gve_close,
#if (LINUX_VERSION_CODE < KERNEL_VERSION(4,11,0)) || (RHEL_VERSION_LTE(7,6))
	.ndo_get_stats64 = backport_gve_get_stats,
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(4,11.0) */
	
	.ndo_get_stats64	=	gve_get_stats,
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,11.0) */
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,6,0) || RHEL_VERSION_GTE(8, 3) || UBUNTU_VERSION_CODE >= UBUNTU_VERSION(5,4,0,1071) || defined(KUNIT_KERNEL))
	.ndo_tx_timeout         =       gve_tx_timeout,
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5,6,0) || RHEL_VERSION_GTE(8, 3) || UBUNTU_VERSION_CODE >= UBUNTU_VERSION(5,4,0,1071) || defined(KUNIT_KERNEL) */
	.ndo_tx_timeout = backport_gve_tx_timeout,
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,6,0) || RHEL_VERSION_GTE(8, 3) || UBUNTU_VERSION_CODE >= UBUNTU_VERSION(5,4,0,1071) || defined(KUNIT_KERNEL)) */
	
	.ndo_set_features	=	gve_set_features,
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
	.ndo_bpf		=	gve_xdp,
	.ndo_xdp_xmit		=	gve_xdp_xmit,
	.ndo_xsk_wakeup		=	gve_xsk_wakeup,
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,6,0)
	.ndo_hwtstamp_get	=	gve_get_ts_config,
	.ndo_hwtstamp_set	=	gve_set_ts_config,
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5,15,0) || RHEL_VERSION_GTE(9, 0)
	.ndo_eth_ioctl = gve_eth_ioctl,
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5,9,0)
	
	.ndo_do_ioctl = gve_eth_ioctl,
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,6,0) */

};

static void gve_handle_status(struct gve_priv *priv, u32 status)
{
	if (GVE_DEVICE_STATUS_RESET_MASK & status) {
		dev_info(&priv->pdev->dev, "Device requested reset.\n");
		gve_set_do_reset(priv->adapter);
	}
	if (GVE_DEVICE_STATUS_REPORT_STATS_MASK & status) {
		priv->stats_report_trigger_cnt++;
		gve_set_do_report_stats(priv->adapter);
	}
}

static void gve_handle_reset(struct gve_priv *priv)
{
	/* A service task will be scheduled at the end of probe to catch any
	 * resets that need to happen, and we don't want to reset until
	 * probe is done.
	 */
	if (gve_get_probe_in_progress(priv->adapter))
		return;

	if (gve_get_do_reset(priv->adapter)) {
		rtnl_lock();
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) || RHEL_VERSION_GTE(10,2)
		netdev_lock(priv->dev);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
		WARN(gve_reset(priv), "Failed to reset");
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)|| RHEL_VERSION_GTE(10,2)
		netdev_unlock(priv->dev);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
		rtnl_unlock();
	}
}

void gve_handle_report_stats(struct gve_priv *priv)
{
	struct stats *stats = priv->stats_report->stats;
	int idx, stats_idx = 0;
	unsigned int start = 0;
	u64 tx_bytes;

	if (!gve_get_report_stats(priv))
		return;

	be64_add_cpu(&priv->stats_report->written_count, 1);
	/* tx stats */
	if (priv->tx) {
		for (idx = 0; idx < gve_num_tx_queues(priv); idx++) {
			u32 last_completion = 0;
			u32 tx_frames = 0;

			/* DQO doesn't currently support these metrics. */
			if (gve_is_gqi(priv)) {
				last_completion = priv->tx[idx].done;
				tx_frames = priv->tx[idx].req;
			}

			do {
				start = u64_stats_fetch_begin(&priv->tx[idx].statss);
				tx_bytes = priv->tx[idx].bytes_done;
			} while (u64_stats_fetch_retry(&priv->tx[idx].statss, start));
			stats[stats_idx++] = (struct stats) {
				.stat_name = cpu_to_be32(TX_WAKE_CNT),
				.value = cpu_to_be64(priv->tx[idx].wake_queue),
				.queue_id = cpu_to_be32(idx),
			};
			stats[stats_idx++] = (struct stats) {
				.stat_name = cpu_to_be32(TX_STOP_CNT),
				.value = cpu_to_be64(priv->tx[idx].stop_queue),
				.queue_id = cpu_to_be32(idx),
			};
			stats[stats_idx++] = (struct stats) {
				.stat_name = cpu_to_be32(TX_FRAMES_SENT),
				.value = cpu_to_be64(tx_frames),
				.queue_id = cpu_to_be32(idx),
			};
			stats[stats_idx++] = (struct stats) {
				.stat_name = cpu_to_be32(TX_BYTES_SENT),
				.value = cpu_to_be64(tx_bytes),
				.queue_id = cpu_to_be32(idx),
			};
			stats[stats_idx++] = (struct stats) {
				.stat_name = cpu_to_be32(TX_LAST_COMPLETION_PROCESSED),
				.value = cpu_to_be64(last_completion),
				.queue_id = cpu_to_be32(idx),
			};
			stats[stats_idx++] = (struct stats) {
				.stat_name = cpu_to_be32(TX_TIMEOUT_CNT),
				.value = cpu_to_be64(priv->tx[idx].queue_timeout),
				.queue_id = cpu_to_be32(idx),
			};
		}
	}
	/* rx stats */
	if (priv->rx) {
		for (idx = 0; idx < priv->rx_cfg.num_queues; idx++) {
			stats[stats_idx++] = (struct stats) {
				.stat_name = cpu_to_be32(RX_NEXT_EXPECTED_SEQUENCE),
				.value = cpu_to_be64(priv->rx[idx].desc.seqno),
				.queue_id = cpu_to_be32(idx),
			};
			stats[stats_idx++] = (struct stats) {
				.stat_name = cpu_to_be32(RX_BUFFERS_POSTED),
				.value = cpu_to_be64(priv->rx[idx].fill_cnt),
				.queue_id = cpu_to_be32(idx),
			};
		}
	}
}

/* Handle NIC status register changes, reset requests and report stats */
static void gve_service_task(struct work_struct *work)
{
	struct gve_priv *priv = container_of(work, struct gve_priv,
					     service_task);
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;

	if (!priv->adapter->mailbox_mode)
		gve_handle_status(priv,
				  ioread32be(&priv->reg_bar0->device_status));

	gve_handle_reset(priv);
	if (ops->report_link_status && gve_get_device_rings_ok(priv->adapter)) {
		ops->report_link_status(priv->adapter);
		gve_handle_link_status(priv);
	}
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,3,0))
static const struct xdp_metadata_ops gve_xdp_metadata_ops = {
	.xmo_rx_timestamp	= gve_xdp_rx_timestamp,
};
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,3,0)) */

static void gve_set_xdp_features(struct gve_priv *priv)
{
	xdp_features_t xdp_features;

	if (priv->queue_format == GVE_GQI_QPL_FORMAT) {
		xdp_features = NETDEV_XDP_ACT_BASIC;
		xdp_features |= NETDEV_XDP_ACT_REDIRECT;
		xdp_features |= NETDEV_XDP_ACT_XSK_ZEROCOPY;
	} else if (priv->queue_format == GVE_DQO_RDA_FORMAT) {
		xdp_features = NETDEV_XDP_ACT_BASIC;
		xdp_features |= NETDEV_XDP_ACT_REDIRECT;
		xdp_features |= NETDEV_XDP_ACT_XSK_ZEROCOPY;
	} else {
		xdp_features = 0;
	}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0)) || RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(10,2)
	xdp_set_features_flag_locked(priv->dev, xdp_features);
#else /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0)) || RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(10,2) */
	xdp_set_features_flag(priv->dev, xdp_features);
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0)) || RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(10,2) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,3,0))
	if (!gve_is_gqi(priv))
		priv->dev->xdp_metadata_ops = &gve_xdp_metadata_ops;
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,3,0)) */
}

static int gve_adminq_get_device_properties(struct gve_adapter *adapter)
{
	int err;

	err = gve_adminq_verify_driver_compatibility(adapter);
	if (err) {
		dev_err(&adapter->pdev->dev,
			"Could not verify driver compatibility: err=%d\n", err);
		return err;
	}

	/* Get the initial information we need from the device */
	err = gve_adminq_describe_device(adapter);
	if (err) {
		dev_err(&adapter->pdev->dev,
			"Could not get device information: err=%d\n", err);
		return err;
	}

	return 0;
}

static void gve_set_default_desc_cnt(struct gve_priv *priv,
				     const struct gve_device_info *device_info)
{
	priv->tx_desc_cnt = device_info->default_tx_ring_size;
	priv->rx_desc_cnt = device_info->default_rx_ring_size;
	priv->max_tx_desc_cnt = device_info->max_tx_ring_size;
	priv->max_rx_desc_cnt = device_info->max_rx_ring_size;
	priv->min_tx_desc_cnt = device_info->min_tx_ring_size;
	priv->min_rx_desc_cnt = device_info->min_rx_ring_size;
}

static void gve_set_default_rss_sizes(struct gve_priv *priv,
				      const struct gve_device_info *device_info)
{
	/* Get/set RSS configuration not supported for GQ. */
	if (gve_is_gqi(priv))
		return;

	priv->rss_key_size = device_info->rss_key_size;
	priv->rss_lut_size = device_info->rss_lut_size;
	priv->cache_rss_config = false;

	if (!priv->rss_key_size || !priv->rss_lut_size) {
	 	priv->cache_rss_config = true;
		priv->rss_key_size = GVE_RSS_KEY_SIZE;
		priv->rss_lut_size = GVE_RSS_INDIR_SIZE;
	}


	//TODO: mbx for RSS?
}

static void gve_set_buf_sizes(struct gve_priv *priv,
			      struct gve_device_info *device_info)
{
	priv->max_rx_buffer_size = device_info->max_rx_buffer_size;

	if (gve_is_dqo(priv) &&
	    device_info->max_rx_buffer_size > GVE_DEFAULT_RX_BUFFER_SIZE) {
		priv->rx_cfg.packet_buffer_size = device_info->max_rx_buffer_size;
#if (LINUX_VERSION_CODE < KERNEL_VERSION(6,8,0))
		priv->ethtool_flags |= BIT(GVE_PRIV_FLAGS_ENABLE_MAX_RX_BUFFER_SIZE);
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(6,8,0) */
	}

	priv->header_buf_size = device_info->header_buf_size;
}

static void gve_set_default_buf_sizes(struct gve_priv *priv)
{
	priv->rx_cfg.packet_buffer_size = GVE_DEFAULT_RX_BUFFER_SIZE;
	priv->max_rx_buffer_size = GVE_DEFAULT_RX_BUFFER_SIZE;
};

static int gve_setup_device(struct gve_priv *priv)
{
	int err;

	if (priv->adapter && priv->adapter->device_info)
		priv->tx_padto_len = priv->adapter->device_info->tx_padto_len;

	gve_set_xdp_features(priv);
	err = gve_alloc_control_plane_resources(priv);
	if (err)
		return err;

	err = gve_setup_control_plane_resources(priv);
	if (err)
		goto err_free_resources;

	err = gve_setup_notify_blocks(priv);
	if (err)
		goto err_teardown_resources;
	return 0;

err_teardown_resources:
	gve_teardown_control_plane_resources(priv);
err_free_resources:
	gve_free_control_plane_resources(priv);
	return err;
}

static int gve_init_priv(struct gve_priv *priv)
{
	struct gve_adapter *adapter = priv->adapter;
	int err;
	u8 *mac;
	u16 mtu;
	u8 __maybe_unused hardcode_mac[ETH_ALEN] = { 0x42, 0x01, 0x0a,
						     0x88, 0x00, 0x10 };

	/* set queue format after device negotiation */
	priv->queue_format = adapter->device_info->queue_format;
	if (priv->queue_format == GVE_QUEUE_FORMAT_UNSPECIFIED) {
		dev_err(&priv->pdev->dev,
			"%s: queue_format is unset after negotiation!\n",
			__func__);
		err = -EINVAL;
		goto err;
	}

	if (adapter->ctrl_ops->set_num_ntfy_blks) {
		err = adapter->ctrl_ops->set_num_ntfy_blks(adapter);
		if (err) {
			dev_err(&priv->pdev->dev,
				"Could not setup notify blocks: err=%d\n", err);
			goto err;
		}
	}

	if (adapter->ctrl_ops->set_num_queues) {
		adapter->ctrl_ops->set_num_queues(adapter);
		dev_info(&priv->pdev->dev, "TX queues %d, RX queues %d\n",
			 priv->tx_cfg.num_queues, priv->rx_cfg.num_queues);
		dev_info(&priv->pdev->dev, "Max TX queues %d, Max RX queues %d\n",
			 priv->tx_cfg.max_queues, priv->rx_cfg.max_queues);
	}

	if (!gve_is_gqi(priv)) {
		priv->tx_coalesce_usecs = GVE_TX_IRQ_RATELIMIT_US_DQO;
		priv->rx_coalesce_usecs = GVE_RX_IRQ_RATELIMIT_US_DQO;
		priv->dev->hw_features |= NETIF_F_GSO_UDP_L4;
		priv->dev->features |= NETIF_F_GSO_UDP_L4;

		if (adapter->device_info->gro_hw_supported) {
			priv->dev->hw_features |= NETIF_F_GRO_HW;
			if (adapter->device_info->gro_hw_default_enable)
				priv->dev->features |= NETIF_F_GRO_HW;
		}

		/* Big TCP is only supported on DQO */
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,2,1))
		netif_set_tso_max_size(priv->dev, GVE_DQO_TX_MAX);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,2,1) */
	}

	priv->max_flow_rules = adapter->device_info->max_flow_rules;
	if (priv->max_flow_rules)
		priv->dev->hw_features |= NETIF_F_NTUPLE;

	mtu = adapter->device_info->max_mtu;
	if (mtu < ETH_MIN_MTU) {
		dev_err(&priv->pdev->dev, "MTU %d below minimum MTU\n", mtu);
		err = -EINVAL;
		goto err;
	}
#if (LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0))
	priv->max_mtu = mtu;
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0) */
	priv->dev->max_mtu = mtu;
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0) */
#if (LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0))
	priv->dev->mtu = priv->max_mtu;
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0) */
#if (LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0))
	priv->dev->mtu = priv->max_mtu;
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0) */
	priv->dev->mtu = priv->dev->max_mtu;
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0) */
#endif /* LINUX_VERSION_CODE < KERNEL_VERSION(4,10,0) */

	mac = adapter->device_info->mac;
	// mac = hardcode_mac;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5,15,0)
	eth_hw_addr_set(priv->dev, mac);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(3,14,0)
	ether_addr_copy(priv->dev->dev_addr, mac);
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(3,14,0) */
	memcpy(priv->dev->dev_addr, mac, ETH_ALEN);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(3,14,0) */
	dev_info(&priv->pdev->dev, "MAC addr: %pM\n", mac);

	/* set default descriptor counts */
	priv->modify_ring_size_enabled =
		adapter->device_info->modify_ring_size_enabled;
	gve_set_default_desc_cnt(priv, adapter->device_info);

	gve_set_default_rss_sizes(priv, adapter->device_info);

	gve_set_default_buf_sizes(priv);

	gve_set_buf_sizes(priv, adapter->device_info);

	priv->num_event_counters = adapter->device_info->num_event_counters;

	priv->numa_node = dev_to_node(&priv->pdev->dev);
	priv->tx_cfg.num_xdp_queues = 0;
	priv->rx_copybreak = GVE_DEFAULT_RX_COPYBREAK;
	priv->ts_config.tx_type = HWTSTAMP_TX_OFF;
	priv->ts_config.rx_filter = HWTSTAMP_FILTER_NONE;

	priv->nic_timestamp_supported = adapter->device_info->nic_timestamp_supported;
	priv->clk_read_type = adapter->device_info->clk_read_type;
	priv->dev_clk_ns_l = adapter->dev_clk_ns_l;
	priv->dev_clk_ns_h = adapter->dev_clk_ns_h;
	priv->dev_art_ns_l = adapter->dev_art_ns_l;
	priv->dev_art_ns_h = adapter->dev_art_ns_h;
	priv->dev_clk_cmd_sync = adapter->dev_clk_cmd_sync;

	err = gve_setup_device(priv);
	if (err) {
		dev_err(&priv->pdev->dev,
			"Could not setup device: err=%d\n", err);
		return err;
	}
	return 0;

err:
	return err;
}

static int gve_recover(struct gve_priv *priv, bool was_up)
{
	struct gve_adapter *adapter = priv->adapter;
	int err;

	if (adapter->ctrl_ops->init_ctrl_plane) {
		err = adapter->ctrl_ops->init_ctrl_plane(adapter);
		if (err) {
			dev_err(&priv->pdev->dev,
				"Failed to alloc ctrl queue: err=%d\n", err);
			err = -ENOMEM;
			goto err;
		}
	} else {
		err = -ENOMEM;
		goto err;
	}

	/* Call get_device_properties to allow device to reset (b/474647114). */
	if (adapter->ctrl_ops->get_device_properties) {
		adapter->device_info->queue_format = GVE_QUEUE_FORMAT_UNSPECIFIED;
		err = adapter->ctrl_ops->get_device_properties(adapter);
		if (err) {
			dev_err(&adapter->pdev->dev,
				"Failed to get device properties\n");
			goto free_ctrl_plane;
		}
	}

	err = gve_setup_device(priv);
	if (err)
		goto free_ctrl_plane;
	if (was_up) {
		err = gve_open(priv->dev);
		if (err)
			goto free_ctrl_plane;
	}
	return 0;

free_ctrl_plane:
	if (adapter->ctrl_ops->free_ctrl_plane)
		adapter->ctrl_ops->free_ctrl_plane(adapter);
err:
	dev_err(&priv->pdev->dev, "Recover failed! !!! DISABLING ALL QUEUES !!!\n");
	gve_turndown(priv);
	return err;
}

int gve_reset(struct gve_priv *priv)
{
	const struct gve_ctrl_ops *ops = priv->adapter->ctrl_ops;
	bool was_up = netif_running(priv->dev);
	int err;

	if (gve_get_reset_in_progress(priv->adapter))
		return 0;

	dev_info(&priv->pdev->dev, "Performing reset\n");
	gve_clear_do_reset(priv->adapter);
	gve_set_reset_in_progress(priv->adapter);

	gve_teardown_notify_blocks(priv);
	gve_teardown_control_plane_resources(priv);

	if (was_up)
		gve_queues_stop(priv);
	if (ops->destroy_queues)
		ops->destroy_queues(priv->adapter);

	/* Reset the device by releasing the AQ.
	 * Rings and other resources within the NIC are implicitly destroyed.
	 */
	ops->free_ctrl_plane(priv->adapter);

	gve_queues_mem_remove(priv);
	gve_free_control_plane_resources(priv);

	err = gve_recover(priv, was_up);
	if (err) {
		gve_clear_device_rings_ok(priv->adapter);
		dev_info(&priv->pdev->dev,
			 "Failed to recover in reset: %d\n", err);
	}

	gve_clear_reset_in_progress(priv->adapter);
	priv->reset_cnt++;
	priv->interface_up_cnt = 0;
	priv->interface_down_cnt = 0;
	priv->stats_report_trigger_cnt = 0;
	return err;
}

void gve_adminq_write_version(u8 __iomem *driver_version_register)
{
	const char *c = gve_version_prefix;

	while (*c) {
		writeb(*c, driver_version_register);
		c++;
	}

	c = gve_version_str;
	while (*c) {
		writeb(*c, driver_version_register);
		c++;
	}
	writeb('\n', driver_version_register);
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
static int gve_rx_queue_stop(struct net_device *dev, void *per_q_mem, int idx)
{
	struct gve_priv *priv = netdev_priv(dev);
	struct gve_rx_ring *gve_per_q_mem;
	int err;

	if (!priv->rx)
		return -EAGAIN;

	/* Destroying queue 0 while other queues exist is not supported in DQO */
	if (!gve_is_gqi(priv) && idx == 0)
		return -ERANGE;

	/* Single-queue destruction requires quiescence on all queues */
	gve_turndown(priv);

	/* This failure will trigger a reset - no need to clean up */
	err = gve_adminq_destroy_single_rx_queue(priv, idx);
	if (err)
		return err;

	if (gve_is_qpl(priv)) {
		/* This failure will trigger a reset - no need to clean up */
		err = gve_unregister_qpl(priv, gve_rx_get_qpl(priv, idx));
		if (err)
			return err;
	}

	gve_rx_stop_ring(priv, idx);

	/* Turn the unstopped queues back up */
	gve_turnup_and_check_status(priv);

	gve_per_q_mem = (struct gve_rx_ring *)per_q_mem;
	*gve_per_q_mem = priv->rx[idx];
	memset(&priv->rx[idx], 0, sizeof(priv->rx[idx]));
	return 0;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
static void gve_rx_queue_mem_free(struct net_device *dev, void *per_q_mem)
{
	struct gve_priv *priv = netdev_priv(dev);
	struct gve_rx_alloc_rings_cfg cfg = {0};
	struct gve_rx_ring *gve_per_q_mem;

	gve_per_q_mem = (struct gve_rx_ring *)per_q_mem;
	gve_rx_get_curr_alloc_cfg(priv, &cfg);

	if (gve_is_gqi(priv))
		gve_rx_free_ring_gqi(priv, gve_per_q_mem, &cfg);
	else
		gve_rx_free_ring_dqo(priv, gve_per_q_mem, &cfg);
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
static int gve_rx_queue_mem_alloc(struct net_device *dev
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0)
				  ,
				  struct netdev_queue_config *qcfg
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0) */
				  ,
				  void *per_q_mem, int idx)
{
	struct gve_priv *priv = netdev_priv(dev);
	struct gve_rx_alloc_rings_cfg cfg = {0};
	struct gve_rx_ring *gve_per_q_mem;
	int err;

	if (!priv->rx)
		return -EAGAIN;

	gve_per_q_mem = (struct gve_rx_ring *)per_q_mem;
	gve_rx_get_curr_alloc_cfg(priv, &cfg);

	if (gve_is_gqi(priv))
		err = gve_rx_alloc_ring_gqi(priv, &cfg, gve_per_q_mem, idx);
	else
		err = gve_rx_alloc_ring_dqo(priv, &cfg, gve_per_q_mem, idx);

	return err;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
static int gve_rx_queue_start(struct net_device *dev
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0)
			      ,
			      struct netdev_queue_config *qcfg
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(7,0,0) */
			      ,
			      void *per_q_mem, int idx)
{
	struct gve_priv *priv = netdev_priv(dev);
	struct gve_rx_ring *gve_per_q_mem;
	int err;

	if (!priv->rx)
		return -EAGAIN;

	gve_per_q_mem = (struct gve_rx_ring *)per_q_mem;
	priv->rx[idx] = *gve_per_q_mem;

	/* Single-queue creation requires quiescence on all queues */
	gve_turndown(priv);

	gve_rx_start_ring(priv, idx);

	if (gve_is_qpl(priv)) {
		/* This failure will trigger a reset - no need to clean up */
		err = gve_register_qpl(priv, gve_rx_get_qpl(priv, idx));
		if (err)
			goto abort;
	}

	/* This failure will trigger a reset - no need to clean up */
	err = gve_adminq_create_single_rx_queue(priv, idx);
	if (err)
		goto abort;

	if (gve_is_gqi(priv))
		gve_rx_write_doorbell(priv, &priv->rx[idx]);
	else
		gve_rx_post_buffers_dqo(&priv->rx[idx]);

	/* Turn the unstopped queues back up */
	gve_turnup_and_check_status(priv);
	return 0;

abort:
	gve_rx_stop_ring(priv, idx);

	/* All failures in this func result in a reset, by clearing the struct
	 * at idx, we prevent a double free when that reset runs. The reset,
	 * which needs the rtnl lock, will not run till this func returns and
	 * its caller gives up the lock.
	 */
	memset(&priv->rx[idx], 0, sizeof(priv->rx[idx]));
	return err;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
static const struct netdev_queue_mgmt_ops gve_queue_mgmt_ops = {
	.ndo_queue_mem_size	=	sizeof(struct gve_rx_ring),
	.ndo_queue_mem_alloc	=	gve_rx_queue_mem_alloc,
	.ndo_queue_mem_free	=	gve_rx_queue_mem_free,
	.ndo_queue_start	=	gve_rx_queue_start,
	.ndo_queue_stop		=	gve_rx_queue_stop,
};
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
static void gve_get_rx_queue_stats(struct net_device *dev, int idx,
				   struct netdev_queue_stats_rx *rx_stats)
{
	struct gve_priv *priv = netdev_priv(dev);
	struct gve_rx_ring *rx;
	unsigned int start;

	if (!priv->rx)
		return;
	rx = &priv->rx[idx];

	do {
		start = u64_stats_fetch_begin(&rx->statss);
		rx_stats->packets = rx->rpackets;
		rx_stats->bytes = rx->rbytes;
		rx_stats->alloc_fail = rx->rx_skb_alloc_fail +
				       rx->rx_buf_alloc_fail;
	} while (u64_stats_fetch_retry(&rx->statss, start));
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
static void gve_get_tx_queue_stats(struct net_device *dev, int idx,
				   struct netdev_queue_stats_tx *tx_stats)
{
	struct gve_priv *priv = netdev_priv(dev);
	struct gve_tx_ring *tx;
	unsigned int start;

	if (!priv->tx)
		return;
	tx = &priv->tx[idx];

	do {
		start = u64_stats_fetch_begin(&tx->statss);
		tx_stats->packets = tx->pkt_done;
		tx_stats->bytes = tx->bytes_done;
	} while (u64_stats_fetch_retry(&tx->statss, start));
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
static void gve_get_base_stats(struct net_device *dev,
			       struct netdev_queue_stats_rx *rx,
			       struct netdev_queue_stats_tx *tx)
{
	rx->packets = 0;
	rx->bytes = 0;
	rx->alloc_fail = 0;

	tx->packets = 0;
	tx->bytes = 0;
}
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
static const struct netdev_stat_ops gve_stat_ops = {
	.get_queue_stats_rx	= gve_get_rx_queue_stats,
	.get_queue_stats_tx	= gve_get_tx_queue_stats,
	.get_base_stats		= gve_get_base_stats,
};
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

static bool gve_check_mailbox_mode(const struct pci_dev *pdev)
{
	if (pdev->device == PCI_DEV_ID_GVNIC_MBX) {
		/* TODO: remove debug message */
		dev_info(&pdev->dev, "Device in mailbox mode\n");
		return true;
	}

	return false;
}

static const struct gve_ctrl_ops gve_mbx_ops = {
	.init_ctrl_plane	= gve_initialize_mbx,
	.free_ctrl_plane	= gve_free_mailbox,
	.get_device_properties	= gve_mbx_negotiate_caps,
	.map_db_bar		= gve_mbx_map_db_bar,
	.unmap_db_bar		= gve_mbx_unmap_db_bar,
	.set_num_queues		= gve_mbx_set_num_queues,
	.set_num_ntfy_blks	= gve_mbx_set_ntfy_blks,
	.get_max_queues		= gve_mbx_get_max_queues,
	.report_link_speed	= gve_mbx_report_link_status,
	.report_link_status	= gve_mbx_report_link_status,
	.get_ptype_map		= gve_mbx_get_ptype_map,
	.query_rss		= gve_mbx_query_rss,
	.configure_rss		= gve_mbx_configure_rss,
	.request_db_info	= gve_mbx_request_db_info,
	.setup_mgmt_irq		= gve_mbx_setup_mgmt_irq,
	.teardown_mgmt_irq	= gve_mbx_teardown_mgmt_irq,
	.create_queues		= gve_mbx_create_queues,
	.destroy_queues		= gve_mbx_disable_queues,
	.write_q_doorbell	= gve_mbx_write_q_doorbell,
	.write_irq_doorbell_dqo	= gve_mbx_write_irq_doorbell_dqo,
	.query_flow_rules	= gve_mbx_query_flow_rules,
	.add_flow_rule		= gve_mbx_add_flow_rule,
	.del_flow_rule		= gve_mbx_del_flow_rule,
	.reset_flow_rules	= gve_mbx_reset_flow_rules,
};

static const struct gve_ctrl_ops gve_adminq_ops = {
	.init_ctrl_plane	= gve_adminq_init,
	.free_ctrl_plane	= gve_adminq_free,
	.get_device_properties	= gve_adminq_get_device_properties,
	.map_db_bar		= gve_adminq_map_db_bar,
	.unmap_db_bar		= gve_adminq_unmap_db_bar,
	.set_num_queues		= gve_adminq_set_num_queues,
	.set_num_ntfy_blks	= gve_adminq_set_num_ntfy_blks,
	.get_max_queues		= gve_adminq_get_max_queues,
	.report_link_speed	= gve_adminq_report_link_speed,
	.report_link_status	= gve_adminq_report_link_status,
	.get_ptype_map		= gve_adminq_get_ptype_map_dqo,
	.setup_stats_report	= gve_adminq_report_stats,
	.query_rss		= gve_adminq_query_rss_config,
	.configure_rss		= gve_adminq_configure_rss,
	.request_db_info	= gve_adminq_request_db_info,
	.free_db_resources	= gve_adminq_free_db_resources,
	.setup_mgmt_irq		= gve_adminq_setup_mgmt_irq,
	.teardown_mgmt_irq	= gve_adminq_teardown_mgmt_irq,
	.create_queues		= gve_adminq_create_queues,
	.destroy_queues		= gve_destroy_rings,
	.write_q_doorbell	= gve_adminq_write_q_doorbell,
	.write_irq_doorbell_dqo	= gve_adminq_write_irq_doorbell_dqo,
	.query_flow_rules	= gve_adminq_query_flow_rules,
	.add_flow_rule		= gve_adminq_add_flow_rule,
	.del_flow_rule		= gve_adminq_del_flow_rule,
	.reset_flow_rules	= gve_adminq_reset_flow_rules,
};

static void gve_free_adapter(struct gve_adapter *adapter) {
	if (!adapter)
		return;

	if (adapter->device_info)
		kfree(adapter->device_info);

	kfree(adapter);
}

static struct gve_adapter *gve_alloc_adapter(void) {
	struct gve_adapter *adapter;

	adapter = kzalloc(sizeof(*adapter), GFP_KERNEL);
	if (!adapter)
		return NULL;

	mutex_init(&adapter->adminq_lock);

	adapter->device_info = kzalloc(sizeof(*adapter->device_info), GFP_KERNEL);
	if (!adapter->device_info)
		goto free_adapter;

	return adapter;

free_adapter:
	kfree(adapter);
	return NULL;
}

static int gve_probe(struct pci_dev *pdev, const struct pci_device_id *ent)
{
	int max_tx_queues = 0, max_rx_queues = 0;
	struct net_device *dev;
	struct gve_adminq_registers __iomem *reg_bar;
	struct gve_adapter *adapter;
	struct gve_priv *priv;
	int err;

	err = pci_enable_device(pdev);
	if (err)
		return err;

	adapter = gve_alloc_adapter();
	if (!adapter) {
		err = -ENOMEM;
		goto abort_with_enabled;
	}

	adapter->mailbox_mode = gve_check_mailbox_mode(pdev);

	err = pci_request_regions(pdev, gve_driver_name);
	if (err)
		goto abort_with_adapter;

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(7,1,0) || RHEL_VERSION_GTE(10,3))
	err = pci_enable_ptm(pdev);
#else /* (LINUX_VERSION_CODE >= KERNEL_VERSION(7,1,0) || RHEL_VERSION_GTE(10,3)) */
	err = pci_enable_ptm(pdev, NULL);
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(7,1,0) || RHEL_VERSION_GTE(10,3)) */
	if (err)
		pci_dbg(pdev, "PCIe PTM is not supported by PCIe bus/controller\n");

	pci_set_master(pdev);
	adapter->pdev = pdev;

	err = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (err) {
		dev_err(&pdev->dev, "Failed to set dma mask: err=%d\n", err);
		goto abort_with_pci_region;
	}

	reg_bar = pci_iomap(pdev, GVE_REGISTER_BAR, 0);
	if (!reg_bar) {
		dev_err(&pdev->dev, "Failed to map pci bar!\n");
		err = -ENOMEM;
		goto abort_with_pci_region;
	}
	adapter->reg_bar0 = reg_bar;

	adapter->service_task_flags = 0x0;
	adapter->state_flags = 0x0;

	/* set control plane operations */
	if (adapter->mailbox_mode)
		adapter->ctrl_ops = &gve_mbx_ops;
	else
		adapter->ctrl_ops = &gve_adminq_ops;

	/* Initialize the ctrl queue */
	if (adapter->ctrl_ops->init_ctrl_plane) {
		err = adapter->ctrl_ops->init_ctrl_plane(adapter);
		if (err) {
			dev_err(&pdev->dev,
				"Failed to alloc ctrl queue: err=%d\n", err);
			err = -ENOMEM;
			goto abort_with_reg_bar;
		}
	} else {
		err = -ENOMEM;
		goto abort_with_reg_bar;
	}


	/* get device properties */
	if (adapter->ctrl_ops->get_device_properties) {
		adapter->device_info->queue_format = GVE_QUEUE_FORMAT_UNSPECIFIED;
		err = adapter->ctrl_ops->get_device_properties(adapter);
		if (err) {
			dev_err(&adapter->pdev->dev,
				"Failed to get device properties\n");
			err = -EINVAL;
			goto abort_with_free_ctrl_plane;
		}
	}

	/* Get max queues to alloc etherdev */
	if (adapter->ctrl_ops->get_max_queues) {
		adapter->ctrl_ops->get_max_queues(adapter, &max_tx_queues,
						  &max_rx_queues);
		if (!max_tx_queues || !max_rx_queues) {
			err = -EINVAL;
			goto abort_with_free_ctrl_plane;
		}
	}

	/* Alloc and setup the netdev and priv */
	dev = alloc_etherdev_mqs(sizeof(*priv), max_tx_queues, max_rx_queues);
	if (!dev) {
		dev_err(&pdev->dev, "could not allocate netdev\n");
		err = -ENOMEM;
		goto abort_with_free_ctrl_plane;
	}
	SET_NETDEV_DEV(dev, &pdev->dev);
	pci_set_drvdata(pdev, dev);
	dev->ethtool_ops = &gve_ethtool_ops;
	dev->netdev_ops = &gve_netdev_ops;
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
	dev->queue_mgmt_ops = &gve_queue_mgmt_ops;
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
	dev->stat_ops = &gve_stat_ops;
#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

	/* Set default and supported features.
	 *
	 * Features might be set in other locations as well (such as
	 * `gve_adminq_describe_device`).
	 */
	dev->hw_features = NETIF_F_HIGHDMA;
	dev->hw_features |= NETIF_F_SG;
	dev->hw_features |= NETIF_F_HW_CSUM;
	dev->hw_features |= NETIF_F_TSO;
	dev->hw_features |= NETIF_F_TSO6;
	dev->hw_features |= NETIF_F_TSO_ECN;
	dev->hw_features |= NETIF_F_RXCSUM;
	dev->hw_features |= NETIF_F_RXHASH;
	dev->features = dev->hw_features;
	dev->watchdog_timeo = 5 * HZ;
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0))
	dev->min_mtu = ETH_MIN_MTU;
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4,10,0) */
	netif_carrier_off(dev);

	priv = netdev_priv(dev);
	priv->adapter = adapter;
	priv->dev = dev;
	priv->pdev = pdev;
	priv->msg_enable = DEFAULT_MSG_LEVEL;
	priv->max_registered_pages = adapter->device_info->max_registered_pages;
	priv->tx_pages_per_qpl = adapter->device_info->tx_pages_per_qpl;
	priv->reg_bar0 = reg_bar;

	adapter->priv = priv;
	if (adapter->ctrl_ops->map_db_bar) {
		err = adapter->ctrl_ops->map_db_bar(adapter);
		if (err) {
			err = -ENOMEM;
			goto abort_with_netdev;
		}
	} else {
		err = -ENOMEM;
		goto abort_with_netdev;
	}

	priv->ethtool_flags = 0x0;

	gve_set_probe_in_progress(adapter);
	priv->gve_wq = alloc_ordered_workqueue("gve", 0);
	if (!priv->gve_wq) {
		dev_err(&pdev->dev, "Could not allocate workqueue");
		err = -ENOMEM;
		goto abort_with_unmap_db_bar;
	}


	INIT_WORK(&priv->service_task, gve_service_task);
	INIT_WORK(&priv->stats_report_task, gve_stats_report_task);

	priv->tx_cfg.max_queues = max_tx_queues;
	priv->rx_cfg.max_queues = max_rx_queues;

	err = gve_init_priv(priv);
	if (err)
		goto abort_with_wq;

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(7,2,0))
	if (!gve_is_gqi(priv) && !gve_is_qpl(priv))
		dev->netmem_tx = NETMEM_TX_DMA;
#elif (LINUX_VERSION_CODE >= KERNEL_VERSION(6,16,0))
	if (!gve_is_gqi(priv) && !gve_is_qpl(priv)) dev->netmem_tx = true;
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(7,2,0) */

	if (priv->nic_timestamp_supported) {
		err = gve_init_clock(priv);
		if (err) {
			dev_warn(&priv->pdev->dev, "Failed to init clock, continuing without PTP support");
			err = 0;
		}
	}

	err = register_netdev(dev);
	if (err)
		goto abort_with_gve_init;

	dev_info(&pdev->dev, "GVE version %s\n", gve_version_str);
	dev_info(&pdev->dev, "GVE queue format %d\n", (int)priv->queue_format);
	gve_clear_probe_in_progress(adapter);
	queue_work(priv->gve_wq, &priv->service_task);
	return 0;

abort_with_gve_init:
	gve_teardown_clock(priv);
	gve_uninit_priv(priv);

abort_with_wq:
	destroy_workqueue(priv->gve_wq);

abort_with_unmap_db_bar:
	if (adapter->ctrl_ops->unmap_db_bar)
		adapter->ctrl_ops->unmap_db_bar(adapter);

abort_with_netdev:
	dev_err(&adapter->pdev->dev, "Failed probe. Freeing netdev.");
	free_netdev(dev);
	pci_set_drvdata(pdev, NULL);

abort_with_free_ctrl_plane:
	if (adapter->ctrl_ops->free_ctrl_plane)
		adapter->ctrl_ops->free_ctrl_plane(adapter);

abort_with_reg_bar:
	pci_iounmap(pdev, reg_bar);

abort_with_pci_region:
	pci_release_regions(pdev);

abort_with_adapter:
	gve_free_adapter(adapter);
	adapter = NULL;

abort_with_enabled:
	pci_disable_device(pdev);
	return err;
}

static void gve_remove(struct pci_dev *pdev)
{
	struct net_device *netdev = pci_get_drvdata(pdev);
	struct gve_adapter *adapter;
	struct gve_priv *priv;
	__be32 __iomem *db_bar;
	void __iomem *reg_bar;

	/* If probe fails, netdev is freed and PCI resources are released. */
	if (!netdev)
		return;

	priv = netdev_priv(netdev);
	adapter = priv->adapter;
	db_bar = priv->db_adminq_bar2;
	reg_bar = priv->reg_bar0;

	unregister_netdev(netdev);
	gve_teardown_clock(priv);
	gve_uninit_priv(priv);
	destroy_workqueue(priv->gve_wq);
	gve_free_adapter(priv->adapter);
	priv->adapter = NULL;
	free_netdev(netdev);
	if (!adapter->mailbox_mode)
		pci_iounmap(pdev, db_bar);
	pci_iounmap(pdev, reg_bar);
	pci_release_regions(pdev);
	pci_disable_device(pdev);
}

static void gve_shutdown(struct pci_dev *pdev)
{
	struct net_device *netdev = pci_get_drvdata(pdev);
	struct gve_priv *priv;
	bool was_up;

	/* If probe fails, netdev is freed. */
	if (!netdev)
		return;

	priv = netdev_priv(netdev);
	was_up = netif_running(priv->dev);

	netif_device_detach(netdev);

	rtnl_lock();
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) || RHEL_VERSION_GTE(10,2)
	netdev_lock(netdev);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
	if (was_up)
		gve_close(priv->dev);
	gve_uninit_priv(priv);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)|| RHEL_VERSION_GTE(10,2)
	netdev_unlock(netdev);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
	rtnl_unlock();
}

static int gve_suspend(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct net_device *netdev = pci_get_drvdata(pdev);
	struct gve_priv *priv;
	bool was_up;

	/* If probe fails, netdev is freed. */
	if (!netdev)
		return -ENODEV;

	priv = netdev_priv(netdev);
	was_up = netif_running(priv->dev);

	priv->suspend_cnt++;
	rtnl_lock();
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) || RHEL_VERSION_GTE(10,2)
	netdev_lock(netdev);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
	if (was_up)
		gve_close(priv->dev);
	gve_uninit_priv(priv);
	priv->up_before_suspend = was_up;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)|| RHEL_VERSION_GTE(10,2)
	netdev_unlock(netdev);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
	rtnl_unlock();
	return 0;
}

static int gve_resume(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct net_device *netdev = pci_get_drvdata(pdev);
	struct gve_priv *priv;
	int err;

	/* If probe fails, netdev is freed. */
	if (!netdev)
		return -ENODEV;

	priv = netdev_priv(netdev);

	priv->resume_cnt++;
	rtnl_lock();
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) || RHEL_VERSION_GTE(10,2)
	netdev_lock(netdev);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
	err = gve_recover(priv, priv->up_before_suspend);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)|| RHEL_VERSION_GTE(10,2)
	netdev_unlock(netdev);
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0) */
	rtnl_unlock();
	return err;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5,17,0)
static DEFINE_SIMPLE_DEV_PM_OPS(gve_pm_ops, gve_suspend, gve_resume);
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(5,17,0) */
#ifdef CONFIG_PM_SLEEP
static SIMPLE_DEV_PM_OPS(gve_pm_ops, gve_suspend, gve_resume);
#endif /* CONFIG_PM_SLEEP */
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(5,17,0) */

static const struct pci_device_id gve_id_table[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_GOOGLE, PCI_DEV_ID_GVNIC) },
	{ PCI_DEVICE(PCI_VENDOR_ID_GOOGLE, PCI_DEV_ID_GVNIC_MBX) },
	{ }
};

static struct pci_driver gve_driver = {
	.name		= gve_driver_name,
	.id_table	= gve_id_table,
	.probe		= gve_probe,
	.remove		= gve_remove,
	.shutdown	= gve_shutdown,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5,17,0)
	.driver.pm	= pm_sleep_ptr(&gve_pm_ops),
#else /* LINUX_VERSION_CODE < KERNEL_VERSION(5,17,0) */
#ifdef CONFIG_PM_SLEEP
	.driver.pm = &gve_pm_ops,
#endif /* CONFIG_PM_SLEEP */
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(5,17,0) */

};

module_pci_driver(gve_driver);

MODULE_DEVICE_TABLE(pci, gve_id_table);
MODULE_AUTHOR("Google, Inc.");
MODULE_DESCRIPTION("Google Virtual NIC Driver");
MODULE_LICENSE("Dual MIT/GPL");
MODULE_VERSION(GVE_VERSION);
