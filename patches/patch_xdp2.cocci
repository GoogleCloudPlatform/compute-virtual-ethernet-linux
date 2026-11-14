@@
@@
struct gve_rx_ring {
	...
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
	/* XDP stuff */
	struct xdp_rxq_info xdp_rxq;
	struct xsk_buff_pool *xsk_pool;
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
	...
};

@@
@@
struct gve_tx_ring {
	...
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
        struct xsk_buff_pool *xsk_pool;
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
	...
};

@@
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_xsk_pool_redirect(struct net_device *dev,
				 struct gve_rx_ring *rx,
				 void *data, int len,
				 struct bpf_prog *xdp_prog)
{
...
}
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

@@
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_xdp_redirect(struct net_device *dev, struct gve_rx_ring *rx,
			    struct xdp_buff *orig, struct bpf_prog *xdp_prog)
{
...
}
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */


@@
type bool;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static bool gve_xdp_done(struct gve_priv *priv, struct gve_rx_ring *rx,
			 struct xdp_buff *xdp, struct bpf_prog *xprog,
			 int xdp_act)
{
...
}
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

@@
type bool;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static void gve_xdp_done_dqo(struct gve_priv *priv, struct gve_rx_ring *rx,
			     struct xdp_buff *xdp, struct bpf_prog *xprog,
			     int xdp_act, struct gve_rx_buf_state_dqo *buf_state)
{
...
}
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

@@
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
static int gve_xdp_tx_dqo(...)
{
...
}
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

@@
@@
+#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0) || RHEL_VERSION_GTE(9,6) || SUSE_VERSION_GTE(15, 7)
xsk_buff_dma_sync_for_cpu(xdp);
+#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0) || RHEL_VERSION_GTE(9,6) || SUSE_VERSION_GTE(15, 7) */
+ xsk_buff_dma_sync_for_cpu(xdp, rx->xsk_pool);
+#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0) || RHEL_VERSION_GTE(9,6) || SUSE_VERSION_GTE(15, 7) */

@ assign @
identifier xprog, xdp;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
	struct bpf_prog *xprog;
	struct xdp_buff xdp;
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

@ gve_rx @
identifier assign.xprog, assign.xdp;
identifier READ_ONCE;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
xprog = READ_ONCE(priv->xdp_prog);
if (xprog && is_only_frag) {
...
}
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

@ assign2 @
identifier xprog;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
	struct bpf_prog *xprog;
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */

@ gve_rx_dqo @
identifier assign2.xprog;
identifier READ_ONCE;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
xprog = READ_ONCE(priv->xdp_prog);
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
...
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0))
if (xprog) {
...
}
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) */

@ assign3 @
identifier xdp_act, rx, XDP_ACT;
@@
(
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
u64 xdp_act;
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
...
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
xdp_act = rx->xdp_actions[XDP_ACT];
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
|
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
u64 xdp_act = rx->xdp_actions[XDP_ACT];
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */
)


@@
identifier assign3.xdp_act, assign3.rx, assign3.XDP_ACT;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL)
	if (xdp_act != rx->xdp_actions[XDP_ACT]) { ... }
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(5,14,0)) || defined(KUNIT_KERNEL) */


@xdp_build_skb@
expression xdp;
expression skb_head, skb_tail;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)) || defined(KUNIT_KERNEL)
skb_head = xdp_build_skb_from_buff(xdp);
+#else /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)) || defined(KUNIT_KERNEL) */
+skb_head = napi_build_skb(xdp->data_hard_start, xdp->frame_sz);
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)) || defined(KUNIT_KERNEL) */
...
skb_tail = skb_head;
+#if (LINUX_VERSION_CODE < KERNEL_VERSION(6,14,0)) || defined(KUNIT_KERNEL)
+skb_reserve(skb_head, xdp->data - xdp->data_hard_start);
+__skb_put(skb_head, xdp->data_end - xdp->data);
+if (xdp->data > xdp->data_meta)
+	skb_metadata_set(skb_head, xdp->data - xdp->data_meta);
+if (rx->dqo.page_pool)
+	skb_mark_for_recycle(skb_head);
+skb_head->protocol = eth_type_trans(skb_head, gve_xdp.gve->dev);
+#endif /* (LINUX_VERSION_CODE < KERNEL_VERSION(6,14,0)) || defined(KUNIT_KERNEL) */

@xdp_build_skb_zc@
expression skb_head;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)) || defined(KUNIT_KERNEL)
skb_head = xdp_build_skb_from_zc(...);
+#else /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)) || defined(KUNIT_KERNEL) */
+if (xdp->data > xdp->data_meta) {
+	int xdp_metasize = xdp->data - xdp->data_meta;
+	skb_head = napi_alloc_skb(napi, buf_len + xdp_metasize);
+	if (skb_head) {
+		__skb_put(skb_head, buf_len + xdp_metasize);
+		memcpy(skb_head->data, xdp->data_meta, buf_len + xdp_metasize);
+		skb_metadata_set(skb_head, xdp_metasize);
+		__skb_pull(skb_head, xdp_metasize);
+		skb_head->protocol = eth_type_trans(skb_head, priv->dev);
+	}
+} else {
+	skb_head = gve_rx_copy_data(priv->dev, napi, xdp->data, buf_len);
+}
+if (skb_head)
+	xsk_buff_free(xdp);
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,14,0)) || defined(KUNIT_KERNEL) */

