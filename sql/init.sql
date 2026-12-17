-- MySQL 8.0.16+. Run once as the schema owner on the dedicated instance.
-- Grant the application user SELECT, INSERT on this table separately.
CREATE DATABASE IF NOT EXISTS lite_perf_dashboard CHARACTER SET utf8mb4;
USE lite_perf_dashboard;
CREATE TABLE IF NOT EXISTS server_performance (
    id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
    host_id VARCHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    sample_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    ts BIGINT NOT NULL COMMENT 'UTC Unix milliseconds at sample window end',
    received_at DATETIME(3) NOT NULL COMMENT 'UTC, from the database clock',
    cpu_percent DOUBLE NOT NULL,
    logical_cpu_count INT UNSIGNED NOT NULL,
    mem_total_bytes BIGINT UNSIGNED NOT NULL,
    mem_available_bytes BIGINT UNSIGNED NOT NULL,
    procfs_wire MEDIUMBLOB NULL COMMENT 'Serialized lite.v1.ProcfsMetrics; NULL for v0.2 frames',
    PRIMARY KEY (id),
    UNIQUE KEY uq_host_sample (host_id, sample_id),
    KEY idx_host_time (host_id, ts, id),
    KEY idx_host_received (host_id, received_at, id),
    CHECK (ts > 0 AND logical_cpu_count > 0),
    CHECK (cpu_percent BETWEEN 0 AND 100),
    CHECK (mem_total_bytes > 0 AND mem_available_bytes <= mem_total_bytes)
) ENGINE=InnoDB;
