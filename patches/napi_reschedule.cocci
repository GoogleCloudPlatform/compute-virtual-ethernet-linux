@@
expression  reschedule,mask,doorbell;
@@

+#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,7,0) || RHEL_VERSION_GTE(9,4) || (RHEL_VERSION_GTE(8,10) && RHEL_VERSION_LT(9,0)) || SUSE_VERSION_GTE(15, 6)
		if (reschedule && napi_schedule(napi))
+#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,7,0) || RHEL_VERSION_GTE(9,4) || (RHEL_VERSION_GTE(8,10) && RHEL_VERSION_LT(9,0)) || SUSE_VERSION_GTE(15, 6) */
+       if (reschedule && napi_reschedule(napi))
+#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(6,7,0) || RHEL_VERSION_GTE(9,4) || (RHEL_VERSION_GTE(8,10) && RHEL_VERSION_LT(9,0)) || SUSE_VERSION_GTE(15, 6) */
			iowrite32be(mask, doorbell);
