#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_port.h"

#include "csilk/messaging/raft.h"
#include "raft_internal.h"

static void
test_raft_consensus_single_node(void)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 1;

    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);
    assert(csilk_raft_get_role(node) == CSILK_RAFT_ROLE_FOLLOWER);

    int res = csilk_raft_node_start(node);
    assert(res == 0);
    assert(csilk_raft_get_role(node) == CSILK_RAFT_ROLE_LEADER);

    csilk_raft_node_free(node);
    printf("test_raft_consensus_single_node passed\n");
}

static void
test_raft_randomized_election_timeout(void)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cluster_size = 3;
    cfg.election_timeout_min_ms = 120;
    cfg.election_timeout_max_ms = 280;

    uint64_t timeouts[5];
    int      has_diff = 0;
    for (uint32_t i = 0; i < 5; i++) {
        cfg.node_id = i + 1U;
        csilk_raft_node_t* n = csilk_raft_node_new(&cfg);
        assert(n != nullptr);
        timeouts[i] = n->election_timeout_ms;
        assert(timeouts[i] >= 120 && timeouts[i] <= 280);
        if (i > 0 && timeouts[i] != timeouts[0]) {
            has_diff = 1;
        }
        csilk_raft_node_free(n);
    }
    assert(has_diff == 1);
    printf("test_raft_randomized_election_timeout passed\n");
}

static void
test_raft_three_node_election_and_replication(void)
{
    csilk_raft_node_t* nodes[3] = {NULL, NULL, NULL};
    uint16_t           ports[3] = {0, 0, 0};

    for (uint32_t i = 0; i < 3; i++) {
        csilk_raft_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.node_id = i + 1U;
        cfg.cluster_size = 3;
        cfg.heartbeat_interval_ms = 25;
        cfg.election_timeout_min_ms = 80;
        cfg.election_timeout_max_ms = 180;
        nodes[i] = csilk_raft_node_new(&cfg);
        assert(nodes[i] != nullptr);
        assert(csilk_raft_node_listen(nodes[i], "127.0.0.1:0") == 0);
        ports[i] = csilk_raft_node_get_port(nodes[i]);
        assert(ports[i] > 0);
    }

    for (uint32_t i = 0; i < 3; i++) {
        for (uint32_t j = 0; j < 3; j++) {
            if (i == j) {
                continue;
            }
            char id_str[16];
            char addr_str[64];
            snprintf(id_str, sizeof(id_str), "%u", j + 1U);
            snprintf(addr_str, sizeof(addr_str), "127.0.0.1:%u", ports[j]);
            assert(csilk_raft_node_add_peer(nodes[i], id_str, addr_str) == 0);
        }
    }

    for (uint32_t i = 0; i < 3; i++) {
        assert(csilk_raft_node_start(nodes[i]) == 0);
    }

    int leader_idx = -1;
    for (int attempt = 0; attempt < 200; attempt++) {
        int leaders = 0;
        int found = -1;
        for (int i = 0; i < 3; i++) {
            if (csilk_raft_get_role(nodes[i]) == CSILK_RAFT_ROLE_LEADER) {
                leaders++;
                found = i;
            }
        }
        if (leaders == 1) {
            leader_idx = found;
            break;
        }
        csilk_test_usleep(15000);
    }
    assert(leader_idx >= 0);

    for (int k = 1; k <= 5; k++) {
        char payload[32];
        snprintf(payload, sizeof(payload), "msg-%d", k);
        uint64_t idx = 0;
        assert(csilk_raft_replicate_wait(
                   nodes[leader_idx], (const uint8_t*)payload, strlen(payload), 2000, &idx) == 0);
        assert(idx == (uint64_t)k);
    }

    /* Wait briefly for followers to apply committed entries via heartbeat */
    for (int attempt = 0; attempt < 100; attempt++) {
        int synced = 0;
        for (int i = 0; i < 3; i++) {
            if (csilk_raft_get_commit_index(nodes[i]) == 5) {
                synced++;
            }
        }
        if (synced == 3) {
            break;
        }
        csilk_test_usleep(15000);
    }

    for (int i = 0; i < 3; i++) {
        assert(csilk_raft_get_commit_index(nodes[i]) == 5);
        uint8_t* data = NULL;
        size_t   len = 0;
        assert(csilk_raft_get_log_entry(nodes[i], 5, NULL, &data, &len) == 0);
        assert(len == 5 && memcmp(data, "msg-5", 5) == 0);
        free(data);
    }

    for (int i = 0; i < 3; i++) {
        csilk_raft_node_free(nodes[i]);
    }
    printf("test_raft_three_node_election_and_replication passed\n");
}

/* Node stop is idempotent; tick drives election/heartbeat timers; apply-cb
 * + committed replay exercise the snapshot-apply and per-entry callbacks.
 * All pure state-machine logic, no live transport required. */
static int g_apply_calls = 0;

static void
on_raft_entry(uint64_t index, uint64_t term, const uint8_t* data, size_t len, void* user_data)
{
    (void)index;
    (void)term;
    (void)data;
    (void)len;
    *(int*)user_data = *(int*)user_data + 1;
}

static void
test_raft_node_lifecycle_and_callbacks(void)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 1;

    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);
    assert(csilk_raft_node_start(node) == 0);

    /* set_apply_cb with a per-entry callback + user_data counter. */
    int counter = 0;
    assert(csilk_raft_set_apply_cb(node, on_raft_entry, NULL, &counter) == 0);

    /* replicate_wait on a single-node cluster commits immediately. */
    uint64_t out_index = 0;
    assert(csilk_raft_replicate_wait(node, (const uint8_t*)"commit-me", 9, 1000, &out_index) == 0);
    assert(out_index >= 1);

    /* Explicit committed replay re-applies any not-yet-applied entries. */
    assert(csilk_raft_replay_committed(node) == 0);

    /* node_tick advances the leader broadcast timer (and interval sync). */
    assert(csilk_raft_node_tick(node, 0) == 0);

    /* node_stop is safe to call on an already-stopped node. */
    assert(csilk_raft_node_stop(node) == 0);
    assert(csilk_raft_node_stop(node) == 0);

    csilk_raft_node_free(node);

    /* NULL-node guards across the lifecycle entry points. */
    assert(csilk_raft_node_stop(nullptr) == -1);
    assert(csilk_raft_node_tick(nullptr, 0) == -1);
    assert(csilk_raft_replay_committed(nullptr) == -1);
    assert(csilk_raft_set_apply_cb(nullptr, on_raft_entry, NULL, nullptr) == -1);
    uint8_t* d = NULL;
    size_t   l = 0;
    assert(csilk_raft_get_log_entry(nullptr, 1, NULL, &d, &l) != 0);
    printf("test_raft_node_lifecycle_and_callbacks passed\n");
}

static void
test_raft_relisten_with_running_transport(void)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 1;
    cfg.heartbeat_interval_ms = 20;
    cfg.election_timeout_min_ms = 60;
    cfg.election_timeout_max_ms = 120;

    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);
    assert(csilk_raft_node_listen(node, "127.0.0.1:0") == 0);
    uint16_t p1 = csilk_raft_node_get_port(node);
    assert(p1 > 0);

    assert(csilk_raft_node_start(node) == 0);
    csilk_test_usleep(20000);

    /* Rebind while transport_thread is actively running; must join transport
     * before closing/replacing listen_fd without EBADF or data race. */
    assert(csilk_raft_node_listen(node, "127.0.0.1:0") == 0);
    uint16_t p2 = csilk_raft_node_get_port(node);
    assert(p2 > 0);
    csilk_test_usleep(20000);

    assert(csilk_raft_node_stop(node) == 0);
    csilk_raft_node_free(node);
    printf("test_raft_relisten_with_running_transport passed\n");
}

/* Records every apply / snapshot callback in arrival order. */
typedef struct {
    int      n;
    char     kind[32];   /* 'S' = snapshot, 'E' = entry */
    uint64_t index[32];
    int      saw_conf_magic;
} apply_log_t;

static void
log_entry_cb(uint64_t index, uint64_t term, const uint8_t* data, size_t len, void* user_data)
{
    (void)term;
    apply_log_t* lg = (apply_log_t*)user_data;
    if (len >= 4) {
        uint32_t magic = 0;
        memcpy(&magic, data, sizeof(magic));
        if (magic == CSILK_RAFT_CONF_MAGIC) {
            lg->saw_conf_magic = 1;
        }
    }
    if (lg->n < 32) {
        lg->kind[lg->n] = 'E';
        lg->index[lg->n] = index;
        lg->n++;
    }
}

static void
log_snap_cb(uint64_t index, uint64_t term, const uint8_t* data, size_t len, void* user_data)
{
    (void)term;
    (void)data;
    (void)len;
    apply_log_t* lg = (apply_log_t*)user_data;
    if (lg->n < 32) {
        lg->kind[lg->n] = 'S';
        lg->index[lg->n] = index;
        lg->n++;
    }
}

static void
test_raft_apply_delivers_every_entry_in_order(void)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 1;
    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);
    assert(csilk_raft_node_start(node) == 0); /* single node -> leader */

    apply_log_t lg;
    memset(&lg, 0, sizeof(lg));
    assert(csilk_raft_set_apply_cb(node, log_entry_cb, log_snap_cb, &lg) == 0);

    /* (a) A batch of 5 entries committed at once: previously only the last
     * one reached apply_cb. */
    for (int i = 0; i < 5; i++) {
        char msg[16];
        int  n = snprintf(msg, sizeof(msg), "e-%d", i + 1);
        assert(csilk_raft_append_log(node, (const uint8_t*)msg, (size_t)n) == (uint64_t)(i + 1));
    }
    assert(csilk_raft_quorum_ack(node, 1) == 5);
    assert(lg.n == 5);
    for (int i = 0; i < 5; i++) {
        assert(lg.kind[i] == 'E' && lg.index[i] == (uint64_t)(i + 1));
    }
    assert(csilk_raft_get_last_applied(node) == 5);

    /* (b) A batch ending with an internal CFG1 membership record: the user
     * entries are delivered, the CFG1 bytes never are. */
    assert(csilk_raft_append_log(node, (const uint8_t*)"e-6", 3) == 6);
    uint8_t conf[sizeof(csilk_raft_conf_entry_hdr_t)];
    memset(conf, 0, sizeof(conf));
    uint32_t magic = CSILK_RAFT_CONF_MAGIC;
    memcpy(conf, &magic, sizeof(magic));
    assert(csilk_raft_append_log(node, conf, sizeof(conf)) == 7);
    assert(csilk_raft_quorum_ack(node, 1) == 7);
    assert(lg.n == 6 && lg.index[5] == 6);
    assert(lg.saw_conf_magic == 0);
    assert(csilk_raft_get_last_applied(node) == 7);

    csilk_raft_node_free(node);
    printf("test_raft_apply_delivers_every_entry_in_order passed\n");
}

static void
test_raft_replay_applies_snapshot_before_entries(void)
{
    char dir[] = "/tmp/csilk_raft_replay_XXXXXX";
    assert(csilk_test_mkdtemp(dir) != nullptr);

    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 1;
    cfg.wal_dir = dir;
    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);
    assert(csilk_raft_node_start(node) == 0); /* single node -> leader */

    for (int i = 0; i < 3; i++) {
        assert(csilk_raft_append_log(node, (const uint8_t*)"pre", 3) != 0);
    }
    assert(csilk_raft_quorum_ack(node, 1) == 3);
    assert(csilk_raft_snapshot_create(node, (const uint8_t*)"STATE", 5) == 0);
    assert(csilk_raft_append_log(node, (const uint8_t*)"post-4", 6) == 4);
    assert(csilk_raft_append_log(node, (const uint8_t*)"post-5", 6) == 5);
    assert(csilk_raft_quorum_ack(node, 1) == 5);

    /* Simulate a freshly recovered state machine that has applied nothing. */
    csilk_mutex_lock(&node->mutex);
    node->last_applied = 0;
    csilk_mutex_unlock(&node->mutex);

    apply_log_t lg;
    memset(&lg, 0, sizeof(lg));
    assert(csilk_raft_set_apply_cb(node, log_entry_cb, log_snap_cb, &lg) == 0);
    assert(csilk_raft_replay_committed(node) == 0);

    /* Snapshot (index 3) must be applied before entries 4 and 5; previously
     * the entry callback fired first and the older snapshot overwrote it. */
    assert(lg.n == 3);
    assert(lg.kind[0] == 'S' && lg.index[0] == 3);
    assert(lg.kind[1] == 'E' && lg.index[1] == 4);
    assert(lg.kind[2] == 'E' && lg.index[2] == 5);

    csilk_raft_node_free(node);
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", dir);
    (void)system(cmd);
    printf("test_raft_replay_applies_snapshot_before_entries passed\n");
}

/* Run one packet through the RPC dispatcher; returns the reply length. */
static size_t
feed_packet(csilk_raft_node_t* node, csilk_raft_msg_type_t type, uint64_t term,
            const uint8_t* body, int blen, uint8_t* reply, size_t reply_cap)
{
    static uint8_t pkt[CSILK_RAFT_RPC_MAX_PACKET];
    assert(blen > 0);
    assert(_csilk_raft_rpc_encode_hdr(type, term, (uint32_t)blen, pkt, sizeof(pkt)) > 0);
    memcpy(pkt + sizeof(csilk_raft_hdr_t), body, (size_t)blen);
    size_t rlen = 0;
    assert(_raft_handle_rpc_packet(node, pkt, sizeof(csilk_raft_hdr_t) + (size_t)blen, NULL,
                                   reply, reply_cap, &rlen) == 0);
    return rlen;
}

static void
test_raft_hardening(void)
{
    static uint8_t body[CSILK_RAFT_RPC_MAX_PACKET];
    uint8_t        reply[512];

    /* 1. A timeout span of exactly 2^32 truncated to a zero modulus. */
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 2;
    cfg.cluster_size = 3;
    cfg.election_timeout_min_ms = 1;
    cfg.election_timeout_max_ms = 1ULL << 32;
    csilk_raft_node_t* n = csilk_raft_node_new(&cfg);
    assert(n != nullptr);
    csilk_raft_node_free(n);

    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 2;
    cfg.cluster_size = 3;
    csilk_raft_node_t* f = csilk_raft_node_new(&cfg);
    assert(f != nullptr);

    /* 2. AppendEntries whose wire index disagrees with prev_log_index + 1 is
     *    rejected instead of being appended out of place. */
    csilk_raft_ae_req_t    ae;
    csilk_raft_log_entry_t ent;
    memset(&ae, 0, sizeof(ae));
    memset(&ent, 0, sizeof(ent));
    ae.term = 1;
    ae.leader_id = 1;
    ae.prev_log_index = 0;
    ae.entry_count = 1;
    ent.index = 7; /* should be 1 */
    ent.term = 1;
    ent.data = (uint8_t*)"x";
    ent.len = 1;
    int blen = _raft_rpc_encode_ae_req(&ae, &ent, 1, body, sizeof(body));
    size_t rlen = feed_packet(f, CSILK_RAFT_MSG_APPEND_ENTRIES_REQ, 1, body, blen, reply,
                              sizeof(reply));
    csilk_raft_ae_resp_t aer;
    assert(_raft_rpc_decode_ae_resp(reply + sizeof(csilk_raft_hdr_t),
                                    rlen - sizeof(csilk_raft_hdr_t), &aer) == 0);
    assert(aer.success == 0);
    assert(csilk_raft_get_last_log_index(f) == 0);

    /* 3. A term of UINT64_MAX is never adopted (next election would wrap). */
    csilk_raft_rv_req_t rv;
    memset(&rv, 0, sizeof(rv));
    rv.term = UINT64_MAX;
    rv.candidate_id = 3;
    snprintf(rv.candidate_str, sizeof(rv.candidate_str), "3");
    blen = _raft_rpc_encode_rv_req(&rv, body, sizeof(body));
    rlen = feed_packet(f, CSILK_RAFT_MSG_REQUEST_VOTE_REQ, UINT64_MAX, body, blen, reply,
                       sizeof(reply));
    assert(rlen == 0);
    assert(csilk_raft_get_term(f) == 1);

    /* 4. InstallSnapshot: unknown sender is ignored once peers exist, and a
     *    huge advertised total_len no longer allocates it all up front. */
    assert(csilk_raft_node_add_peer(f, "1", "127.0.0.1:65001") == 0);
    csilk_raft_is_req_t is;
    uint8_t             chunk[16] = {1, 2, 3};
    memset(&is, 0, sizeof(is));
    is.term = 1;
    is.leader_id = 99; /* not a peer */
    is.last_included_index = 5;
    is.last_included_term = 1;
    is.total_len = 64U * 1024U * 1024U;
    is.chunk_len = sizeof(chunk);
    blen = _raft_rpc_encode_is_req(&is, chunk, body, sizeof(body));
    rlen = feed_packet(f, CSILK_RAFT_MSG_INSTALL_SNAPSHOT_REQ, 1, body, blen, reply,
                       sizeof(reply));
    assert(rlen == 0 && f->snap_rx_buf == NULL);
    is.leader_id = 1;
    blen = _raft_rpc_encode_is_req(&is, chunk, body, sizeof(body));
    rlen = feed_packet(f, CSILK_RAFT_MSG_INSTALL_SNAPSHOT_REQ, 1, body, blen, reply,
                       sizeof(reply));
    assert(rlen > 0);
    assert(f->snap_rx_buf != NULL && f->snap_rx_cap < f->snap_rx_total);
    csilk_raft_node_free(f);

    /* 5. A stale rejection must not rewind a peer below match_index + 1. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 3;
    csilk_raft_node_t* l = csilk_raft_node_new(&cfg);
    assert(l != nullptr);
    assert(csilk_raft_node_add_peer(l, "2", "127.0.0.1:65002") == 0);
    csilk_mutex_lock(&l->mutex);
    l->role = CSILK_RAFT_ROLE_LEADER;
    l->peers[0].match_index = 5;
    l->peers[0].next_index = 6;
    csilk_mutex_unlock(&l->mutex);
    csilk_raft_ae_resp_t stale;
    memset(&stale, 0, sizeof(stale));
    stale.term = 1;
    stale.follower_id = 2;
    stale.success = 0;
    stale.conflict_index = 2;
    blen = _raft_rpc_encode_ae_resp(&stale, body, sizeof(body));
    (void)feed_packet(l, CSILK_RAFT_MSG_APPEND_ENTRIES_RESP, 1, body, blen, reply,
                      sizeof(reply));
    assert(l->peers[0].next_index == 6);
    csilk_raft_node_free(l);

    /* 6. Encoders never leak struct padding onto the wire. */
    csilk_raft_ae_resp_t dirty;
    csilk_raft_ae_resp_t clean;
    memset(&dirty, 0xAB, sizeof(dirty));
    memset(&clean, 0, sizeof(clean));
    dirty.term = clean.term = 9;
    dirty.follower_id = clean.follower_id = 3;
    dirty.success = clean.success = 1;
    dirty.match_index = clean.match_index = 4;
    dirty.conflict_index = clean.conflict_index = 0;
    dirty.conflict_term = clean.conflict_term = 0;
    uint8_t wire[sizeof(csilk_raft_ae_resp_t)];
    assert(_raft_rpc_encode_ae_resp(&dirty, wire, sizeof(wire)) == (int)sizeof(wire));
    assert(memcmp(wire, &clean, sizeof(wire)) == 0);

    /* 7. A peerless node of a 3-node cluster does not self-elect on start,
     *    but its transport still runs so it can receive RPCs. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 4;
    cfg.cluster_size = 3;
    csilk_raft_node_t* j = csilk_raft_node_new(&cfg);
    assert(j != nullptr);
    assert(csilk_raft_node_listen(j, "127.0.0.1:0") == 0);
    assert(csilk_raft_node_start(j) == 0);
    assert(csilk_raft_get_role(j) == CSILK_RAFT_ROLE_FOLLOWER);
    csilk_mutex_lock(&j->mutex);
    int running = j->transport_running;
    csilk_mutex_unlock(&j->mutex);
    assert(running == 1);
    csilk_raft_node_free(j);

    printf("test_raft_hardening passed\n");
}

int
main(void)
{
    test_raft_consensus_single_node();
    test_raft_randomized_election_timeout();
    test_raft_three_node_election_and_replication();
    test_raft_node_lifecycle_and_callbacks();
    test_raft_relisten_with_running_transport();
    test_raft_apply_delivers_every_entry_in_order();
    test_raft_replay_applies_snapshot_before_entries();
    test_raft_hardening();
    printf("All test_raft_consensus tests passed successfully!\n");
    return 0;
}
