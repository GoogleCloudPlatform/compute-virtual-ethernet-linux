@@
identifier work;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
enable_work(...);
+#endif/* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */


@@
expression work;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
disable_work(work);
+#else /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */
+/*Before 6.10, disable_work() didn't exist, so there is no complete
+ * safety from new work being scheduled. Instead, try to cancel work
+ * as a mitigation.
+ */
+cancel_work(work);
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */

@@
expression work;
@@
+#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0))
disable_work_sync(work);
+#else /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */
+/*Before 6.10, disable_work() didn't exist, so there is no complete
+ * safety from new work being scheduled. Instead, try to cancel work
+ * as a mitigation.
+ */
+cancel_work_sync(work);
+#endif /* (LINUX_VERSION_CODE >= KERNEL_VERSION(6,10,0)) */
