#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>

// Only count events. No event arguments, identities or packet contents are read.
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 3);
    __type(key, __u32);
    __type(value, __u64);
} lite_counts SEC(".maps");

static __always_inline int count(__u32 key) {
    __u64 *value = bpf_map_lookup_elem(&lite_counts, &key);
    if (value) __sync_fetch_and_add(value, 1);
    return 0;
}
SEC("raw_tracepoint/sched_switch")
int lite_switch(void *ctx) { return count(0); }
SEC("raw_tracepoint/sched_process_fork")
int lite_fork(void *ctx) { return count(1); }
SEC("raw_tracepoint/tcp_retransmit_skb")
int lite_retrans(void *ctx) { return count(2); }
char LICENSE[] SEC("license") = "GPL";
