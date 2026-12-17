-- Apply once to the v0.3 database before starting the v0.4 Manager.
ALTER TABLE lite_perf_dashboard.server_performance
    ADD INDEX idx_host_received (host_id, received_at, id), ALGORITHM=INPLACE, LOCK=NONE;
