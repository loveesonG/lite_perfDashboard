-- Apply once to the v0.2 database on the dedicated instance, as schema owner.
-- Existing rows retain NULL; no backfill or changes to replay/ordering indexes.
ALTER TABLE lite_perf_dashboard.server_performance
    ADD COLUMN procfs_wire MEDIUMBLOB NULL COMMENT 'Serialized lite.v1.ProcfsMetrics; NULL for v0.2 frames';
