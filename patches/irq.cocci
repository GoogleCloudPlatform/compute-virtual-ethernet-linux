@irq_no_autoen@
expression vector, intr, block_name, block;
@@
+#if LINUX_VERSION_CODE >= KERNEL_VERSION(5,13,0)
err = request_irq(vector, intr, IRQF_NO_AUTOEN, block_name, block);
+#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(5,13,0) */
+irq_set_status_flags(vector, IRQ_NOAUTOEN);
+err = request_irq(vector, intr, 0, block_name, block);
+#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(5,13,0) */
