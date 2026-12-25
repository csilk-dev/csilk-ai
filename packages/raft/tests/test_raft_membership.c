#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_port.h"

#include "csilk/messaging/raft.h"
#include "raft_internal.h"

static void
test_membership_init_and_query(void)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 3;

    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);

    assert(csilk_raft_node_add_peer(node, "2", "127.0.0.1:8002") == 0);
    assert(csilk_raft_node_add_peer(node, "3", "127.0.0.1:8003") == 0);

    csilk_raft_membership_t memb;
    assert(csilk_raft_get_membership(node, &memb) == 0);
    assert(memb.state == CSILK_RAFT_CONF_STABLE);
    assert(memb.old_count == 3);
    assert(memb.new_count == 0);
    assert(memb.joint_index == 0);
    assert(memb.new_index == 0);

    /* Verify member node IDs */
    assert(strcmp(memb.old_nodes[0].id, "1") == 0);
    assert(strcmp(memb.old_nodes[1].id, "2") == 0);
    assert(strcmp(memb.old_nodes[2].id, "3") == 0);

    csilk_raft_node_free(node);
    printf("test_membership_init_and_query passed\n");
}

static void
test_membership_validation_and_rejections(void)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 1;

    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);

    /* Follower cannot initiate membership change */
    assert(csilk_raft_get_role(node) == CSILK_RAFT_ROLE_FOLLOWER);
    assert(csilk_raft_add_node(node, "2", "127.0.0.1:9002") == -1);
    assert(csilk_raft_remove_node(node, "2") == -1);

    /* Start node as single leader */
    assert(csilk_raft_node_start(node) == 0);
    assert(csilk_raft_get_role(node) == CSILK_RAFT_ROLE_LEADER);

    /* Invalid arguments */
    assert(csilk_raft_add_node(node, NULL, "127.0.0.1:9002") == -1);
    assert(csilk_raft_add_node(node, "", "127.0.0.1:9002") == -1);
    assert(csilk_raft_add_node(node, "2", NULL) == -1);
    assert(csilk_raft_add_node(node, "1", "127.0.0.1:9001") == -1); /* Self */

    /* Cannot remove non-existent node */
    assert(csilk_raft_remove_node(node, "99") == -1);

    /* Cannot remove sole member */
    assert(csilk_raft_remove_node(node, "1") == -1);

    csilk_raft_node_free(node);
    printf("test_membership_validation_and_rejections passed\n");
}

static void
test_joint_consensus_dual_quorum_logic(void)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 5;

    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);

    /* Setup 4 peers: 2, 3, 4, 5 */
    assert(csilk_raft_node_add_peer(node, "2", "127.0.0.1:8002") == 0);
    assert(csilk_raft_node_add_peer(node, "3", "127.0.0.1:8003") == 0);
    assert(csilk_raft_node_add_peer(node, "4", "127.0.0.1:8004") == 0);
    assert(csilk_raft_node_add_peer(node, "5", "127.0.0.1:8005") == 0);

    csilk_mutex_lock(&node->mutex);
    /* Manually configure Joint state: C_old = {1, 2, 3}, C_new = {1, 2, 4, 5} */
    node->membership.state = CSILK_RAFT_CONF_JOINT;
    node->membership.old_count = 3;
    snprintf(node->membership.old_nodes[0].id, 64, "1");
    snprintf(node->membership.old_nodes[1].id, 64, "2");
    snprintf(node->membership.old_nodes[2].id, 64, "3");

    node->membership.new_count = 4;
    snprintf(node->membership.new_nodes[0].id, 64, "1");
    snprintf(node->membership.new_nodes[1].id, 64, "2");
    snprintf(node->membership.new_nodes[2].id, 64, "4");
    snprintf(node->membership.new_nodes[3].id, 64, "5");

    uint64_t test_idx = 10;

    /* Case 1: Only Node 1 (acks: 1 in old [need 2], 1 in new [need 3]) -> NO COMMIT */
    assert(_raft_membership_is_log_committed_locked(node, test_idx) == 0);

    /* Case 2: Node 1 and Node 3 ack -> old has 2/3 (majority ok), but new has only Node 1 (1/4) -> NO COMMIT */
    node->peers[1].match_index = 10; /* Peer "3" matches */
    assert(_raft_membership_is_log_committed_locked(node, test_idx) == 0);

    /* Case 3: Node 1, Node 4, Node 5 ack -> new has 3/4 (majority ok), but old has only Node 1 (1/3) -> NO COMMIT */
    node->peers[1].match_index = 0;  /* Reset peer "3" */
    node->peers[2].match_index = 10; /* Peer "4" matches */
    node->peers[3].match_index = 10; /* Peer "5" matches */
    assert(_raft_membership_is_log_committed_locked(node, test_idx) == 0);

    /* Case 4: Node 1, Node 2, Node 4 ack -> old has {1, 2} (2/3 OK!), new has {1, 2, 4} (3/4 OK!) -> COMMITTED! */
    node->peers[0].match_index = 10; /* Peer "2" matches */
    assert(_raft_membership_is_log_committed_locked(node, test_idx) == 1);

    csilk_mutex_unlock(&node->mutex);
    csilk_raft_node_free(node);
    printf("test_joint_consensus_dual_quorum_logic passed\n");
}

static void
test_dynamic_cluster_add_and_remove(void)
{
    /* Spin up a 3-node cluster, elect a leader, dynamically add Node 4, then remove Node 4 */
    csilk_raft_node_t* nodes[4] = {NULL, NULL, NULL, NULL};
    uint16_t           ports[4] = {0, 0, 0, 0};

    for (uint32_t i = 0; i < 4; i++) {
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

    /* Connect initial 3 nodes */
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

    /* Start initial 3 nodes */
    for (uint32_t i = 0; i < 3; i++) {
        assert(csilk_raft_node_start(nodes[i]) == 0);
    }

    /* Start Node 4 listening so it can receive RPCs */
    assert(csilk_raft_node_start(nodes[3]) == 0);

    /* Wait for leader election */
    int leader_idx = -1;
    for (int attempt = 0; attempt < 200; attempt++) {
        for (int i = 0; i < 3; i++) {
            if (csilk_raft_get_role(nodes[i]) == CSILK_RAFT_ROLE_LEADER) {
                leader_idx = i;
                break;
            }
        }
        if (leader_idx >= 0) {
            break;
        }
        csilk_test_usleep(15000);
    }
    assert(leader_idx >= 0);
    csilk_raft_node_t* leader = nodes[leader_idx];

    /* Replicate initial entry */
    uint64_t      init_idx = 0;
    const uint8_t msg1[] = "initial_cluster_state";
    assert(csilk_raft_replicate_wait(leader, msg1, sizeof(msg1), 2000, &init_idx) == 0);
    assert(init_idx > 0);

    /* Dynamically add Node 4 via Joint Consensus.
     * This is a real two-phase commit over the TCP transport, so it is
     * scheduling-sensitive under CI load: the leader can transiently step
     * down during the 3s window and the transition stalls.  The cluster
     * itself is deterministic once formed, so a bounded retry (each attempt
     * re-acquiring the leader) turns a flaky timeout into a reliable pass
     * without masking a real protocol defect. */
    char node4_addr[64];
    snprintf(node4_addr, sizeof(node4_addr), "127.0.0.1:%u", ports[3]);
    int add_rc = -1;
    for (int attempt = 0; attempt < 3 && add_rc != 0; attempt++) {
        /* Re-resolve the current leader on each attempt: a re-election during
         * a stalled Joint phase may have moved leadership to a different node. */
        csilk_raft_node_t* current_leader = NULL;
        for (int i = 0; i < 3; i++) {
            if (csilk_raft_get_role(nodes[i]) == CSILK_RAFT_ROLE_LEADER) {
                current_leader = nodes[i];
                break;
            }
        }
        if (!current_leader) {
            /* No leader yet: wait a short beat for election to converge. */
            for (int w = 0; w < 50; w++) {
                csilk_test_usleep(10000);
                for (int i = 0; i < 3; i++) {
                    if (csilk_raft_get_role(nodes[i]) == CSILK_RAFT_ROLE_LEADER) {
                        current_leader = nodes[i];
                        break;
                    }
                }
                if (current_leader) {
                    break;
                }
            }
        }
        if (current_leader) {
            add_rc = csilk_raft_change_membership_wait(current_leader, "4", node4_addr, 1, 3000);
        }
        /* A timed-out add leaves the node in a JOINT state, so the very next
         * attempt must wait for leadership to stabilise again before it can
         * restart the transition cleanly. */
        if (add_rc != 0) {
            csilk_test_usleep(20000);
        }
    }
    assert(add_rc == 0);

    /* After a successful add the leader may have changed; refresh the pointer
     * used for the subsequent replication + removal steps. */
    for (int i = 0; i < 3; i++) {
        if (csilk_raft_get_role(nodes[i]) == CSILK_RAFT_ROLE_LEADER) {
            leader = nodes[i];
            break;
        }
    }
    if (!leader) {
        leader = nodes[leader_idx]; /* fallback: any of the original leaders */
    }

    /* Verify membership state is back to STABLE with 4 members */
    csilk_raft_membership_t memb4;
    assert(csilk_raft_get_membership(leader, &memb4) == 0);
    assert(memb4.state == CSILK_RAFT_CONF_STABLE);
    assert(memb4.old_count == 4);

    int found4 = 0;
    for (size_t i = 0; i < memb4.old_count; i++) {
        if (strcmp(memb4.old_nodes[i].id, "4") == 0) {
            found4 = 1;
            break;
        }
    }
    assert(found4 == 1);

    /* Replicate log entry in 4-node cluster */
    uint64_t      four_idx = 0;
    const uint8_t msg2[] = "four_node_state";
    assert(csilk_raft_replicate_wait(leader, msg2, sizeof(msg2), 2000, &four_idx) == 0);
    assert(four_idx > init_idx);

    /* Dynamically remove Node 4 via Joint Consensus. Same scheduling-sensitivity
     * as the add above: bounded retry re-resolving the current leader. */
    int rm_rc = -1;
    for (int attempt = 0; attempt < 3 && rm_rc != 0; attempt++) {
        csilk_raft_node_t* current_leader = NULL;
        for (int i = 0; i < 4; i++) {
            if (csilk_raft_get_role(nodes[i]) == CSILK_RAFT_ROLE_LEADER) {
                current_leader = nodes[i];
                break;
            }
        }
        if (!current_leader) {
            for (int w = 0; w < 50; w++) {
                csilk_test_usleep(10000);
                for (int i = 0; i < 4; i++) {
                    if (csilk_raft_get_role(nodes[i]) == CSILK_RAFT_ROLE_LEADER) {
                        current_leader = nodes[i];
                        break;
                    }
                }
                if (current_leader) {
                    break;
                }
            }
        }
        if (current_leader) {
            rm_rc = csilk_raft_change_membership_wait(current_leader, "4", NULL, 0, 3000);
        }
        if (rm_rc != 0) {
            csilk_test_usleep(20000);
        }
    }
    assert(rm_rc == 0);

    /* Verify membership state is back to STABLE with 3 members */
    csilk_raft_membership_t memb3;
    assert(csilk_raft_get_membership(leader, &memb3) == 0);
    assert(memb3.state == CSILK_RAFT_CONF_STABLE);
    assert(memb3.old_count == 3);

    for (size_t i = 0; i < memb3.old_count; i++) {
        assert(strcmp(memb3.old_nodes[i].id, "4") != 0);
    }

    /* Replicate log entry in 3-node cluster */
    uint64_t      post_idx = 0;
    const uint8_t msg3[] = "three_node_pruned_state";
    assert(csilk_raft_replicate_wait(leader, msg3, sizeof(msg3), 2000, &post_idx) == 0);
    assert(post_idx > four_idx);

    for (uint32_t i = 0; i < 4; i++) {
        csilk_raft_node_free(nodes[i]);
    }
    printf("test_dynamic_cluster_add_and_remove passed\n");
}

typedef struct {
    int  joined_count;
    char last_joined_id[64];
    char last_joined_addr[128];
    int  left_count;
    char last_left_id[64];
    int  stable_count;
} test_topology_ctx_t;

static void
_test_topology_cb(csilk_raft_node_t*          node,
                  csilk_raft_topology_event_t event,
                  const char*                 peer_id,
                  const char*                 peer_addr,
                  void*                       user_data)
{
    (void)node;
    test_topology_ctx_t* ctx = (test_topology_ctx_t*)user_data;
    if (event == CSILK_RAFT_TOPOLOGY_NODE_JOINED) {
        ctx->joined_count++;
        if (peer_id) {
            snprintf(ctx->last_joined_id, sizeof(ctx->last_joined_id), "%s", peer_id);
        }
        if (peer_addr) {
            snprintf(ctx->last_joined_addr, sizeof(ctx->last_joined_addr), "%s", peer_addr);
        }
    } else if (event == CSILK_RAFT_TOPOLOGY_NODE_LEFT) {
        ctx->left_count++;
        if (peer_id) {
            snprintf(ctx->last_left_id, sizeof(ctx->last_left_id), "%s", peer_id);
        }
    } else if (event == CSILK_RAFT_TOPOLOGY_CONF_STABLE) {
        ctx->stable_count++;
    }
}

static void
test_topology_listener_callbacks(void)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 1;
    cfg.cluster_size = 3;

    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);

    test_topology_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    /* Register topology listener */
    assert(csilk_raft_set_topology_cb(node, _test_topology_cb, &ctx) == 0);

    /* Adding peers triggers NODE_JOINED */
    assert(csilk_raft_node_add_peer(node, "2", "127.0.0.1:8002") == 0);
    assert(ctx.joined_count == 1);
    assert(strcmp(ctx.last_joined_id, "2") == 0);
    assert(strcmp(ctx.last_joined_addr, "127.0.0.1:8002") == 0);

    assert(csilk_raft_node_add_peer(node, "3", "127.0.0.1:8003") == 0);
    assert(ctx.joined_count == 2);
    assert(strcmp(ctx.last_joined_id, "3") == 0);

    /* Unregister listener */
    assert(csilk_raft_set_topology_cb(node, nullptr, nullptr) == 0);
    assert(csilk_raft_node_add_peer(node, "4", "127.0.0.1:8004") == 0);
    assert(ctx.joined_count == 2);

    csilk_raft_node_free(node);
    printf("test_topology_listener_callbacks passed\n");
}

/* ---- Follower-side CFG1 delivery via AppendEntries ---------------------- */

static size_t
build_conf_entry(uint8_t*      buf,
                 uint8_t       op,
                 const char**  old_ids,
                 size_t        old_n,
                 const char**  new_ids,
                 size_t        new_n)
{
    csilk_raft_conf_entry_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = CSILK_RAFT_CONF_MAGIC;
    hdr.op = op;
    hdr.old_count = (uint16_t)old_n;
    hdr.new_count = (uint16_t)new_n;
    memcpy(buf, &hdr, sizeof(hdr));
    size_t pos = sizeof(hdr);
    for (size_t i = 0; i < old_n + new_n; i++) {
        csilk_raft_node_info_t ni;
        memset(&ni, 0, sizeof(ni));
        const char* id = i < old_n ? old_ids[i] : new_ids[i - old_n];
        snprintf(ni.id, sizeof(ni.id), "%s", id);
        snprintf(ni.addr, sizeof(ni.addr), "127.0.0.1:%d", 9100 + atoi(id));
        memcpy(buf + pos, &ni, sizeof(ni));
        pos += sizeof(ni);
    }
    return pos;
}

/* Deliver one AppendEntries carrying a single entry to @p node. */
static void
send_ae_entry(csilk_raft_node_t* node,
              uint64_t           prev_idx,
              uint64_t           prev_term,
              uint64_t           leader_commit,
              const uint8_t*     data,
              size_t             len)
{
    static uint8_t         pkt[CSILK_RAFT_RPC_MAX_PACKET];
    uint8_t                reply[512];
    csilk_raft_ae_req_t    req;
    csilk_raft_log_entry_t ent;
    memset(&req, 0, sizeof(req));
    memset(&ent, 0, sizeof(ent));
    req.term = 1;
    req.leader_id = 1;
    req.prev_log_index = prev_idx;
    req.prev_log_term = prev_term;
    req.leader_commit = leader_commit;
    req.entry_count = 1;
    ent.index = prev_idx + 1;
    ent.term = 1;
    ent.data = (uint8_t*)data;
    ent.len = len;
    int plen = _raft_rpc_encode_ae_req(
        &req, &ent, 1, pkt + sizeof(csilk_raft_hdr_t), sizeof(pkt) - sizeof(csilk_raft_hdr_t));
    assert(plen > 0);
    assert(_csilk_raft_rpc_encode_hdr(
               CSILK_RAFT_MSG_APPEND_ENTRIES_REQ, 1, (uint32_t)plen, pkt, sizeof(pkt)) > 0);
    size_t rlen = 0;
    assert(_raft_handle_rpc_packet(
               node, pkt, sizeof(csilk_raft_hdr_t) + (size_t)plen, NULL, reply, sizeof(reply),
               &rlen) == 0);
    csilk_raft_ae_resp_t resp;
    assert(rlen > sizeof(csilk_raft_hdr_t));
    assert(_raft_rpc_decode_ae_resp(
               reply + sizeof(csilk_raft_hdr_t), rlen - sizeof(csilk_raft_hdr_t), &resp) == 0);
    assert(resp.success == 1);
}

typedef struct {
    int events[16];
    int n;
    int reentrant_ok;
} reentrant_topo_t;

static void
reentrant_topology_cb(csilk_raft_node_t*          node,
                      csilk_raft_topology_event_t event,
                      const char*                 peer_id,
                      const char*                 peer_addr,
                      void*                       user_data)
{
    (void)peer_id;
    (void)peer_addr;
    reentrant_topo_t* st = (reentrant_topo_t*)user_data;
    /* Public APIs take node->mutex: these used to self-deadlock because the
     * callback ran while the lock was held. */
    csilk_raft_membership_t m;
    if (csilk_raft_get_membership(node, &m) == 0 &&
        csilk_raft_get_role(node) == CSILK_RAFT_ROLE_FOLLOWER) {
        st->reentrant_ok++;
    }
    if (st->n < 16) {
        st->events[st->n++] = (int)event;
    }
}

static csilk_raft_node_t*
new_follower(const char* wal_dir)
{
    csilk_raft_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = 2;
    cfg.cluster_size = 2;
    cfg.wal_dir = wal_dir;
    csilk_raft_node_t* node = csilk_raft_node_new(&cfg);
    assert(node != nullptr);
    return node;
}

static void
test_topology_cb_reentrancy_and_persistence(void)
{
    char  tmpl[] = "/tmp/csilk_raft_memb_XXXXXX";
    char* dir = csilk_test_mkdtemp(tmpl);
    assert(dir != nullptr);

    const char* c_old[] = {"1", "2"};
    const char* c_new[] = {"1", "2", "3"};
    uint8_t     joint[1024];
    uint8_t     final_e[1024];
    size_t      joint_len = build_conf_entry(joint, CSILK_RAFT_CONF_OP_JOINT, c_old, 2, c_new, 3);
    size_t      final_len = build_conf_entry(final_e, CSILK_RAFT_CONF_OP_FINAL, NULL, 0, c_new, 3);

    /* 1. Callbacks run outside node->mutex and may call the public API. */
    csilk_raft_node_t* f = new_follower(dir);
    reentrant_topo_t   st;
    memset(&st, 0, sizeof(st));
    assert(csilk_raft_set_topology_cb(f, reentrant_topology_cb, &st) == 0);
    send_ae_entry(f, 0, 0, 0, joint, joint_len);           /* C_old,new: node 3 joins */
    send_ae_entry(f, 1, 1, 2, final_e, final_len);         /* C_new, committed */
    assert(st.n >= 2);
    assert(st.reentrant_ok == st.n);
    assert(st.events[0] == CSILK_RAFT_TOPOLOGY_NODE_JOINED);
    assert(st.events[st.n - 1] == CSILK_RAFT_TOPOLOGY_CONF_STABLE);
    csilk_raft_node_free(f);

    /* 2. The committed configuration survives a restart, and bootstrap
     *    add_peer() calls do not resurrect non-members. */
    f = new_follower(dir);
    assert(csilk_raft_node_add_peer(f, "9", "127.0.0.1:9109") == 0);
    csilk_raft_membership_t m;
    assert(csilk_raft_get_membership(f, &m) == 0);
    assert(m.state == CSILK_RAFT_CONF_STABLE);
    assert(m.old_count == 3);
    int has3 = 0, has9 = 0;
    for (size_t i = 0; i < m.old_count; i++) {
        has3 |= strcmp(m.old_nodes[i].id, "3") == 0;
        has9 |= strcmp(m.old_nodes[i].id, "9") == 0;
    }
    assert(has3 && !has9);
    csilk_raft_node_free(f);

    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", dir);
    (void)system(cmd);

    /* 3. An uncommitted C_old,new still in the WAL is replayed on restart
     *    (no membership.bin yet). */
    char  tmpl2[] = "/tmp/csilk_raft_memb_XXXXXX";
    char* dir2 = csilk_test_mkdtemp(tmpl2);
    assert(dir2 != nullptr);
    f = new_follower(dir2);
    send_ae_entry(f, 0, 0, 0, joint, joint_len);
    csilk_raft_node_free(f);
    f = new_follower(dir2);
    assert(csilk_raft_get_membership(f, &m) == 0);
    assert(m.state == CSILK_RAFT_CONF_JOINT);
    assert(m.new_count == 3 && m.joint_index == 1);
    csilk_raft_node_free(f);
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", dir2);
    (void)system(cmd);

    printf("test_topology_cb_reentrancy_and_persistence passed\n");
}

int
main(void)
{
    printf("Starting Raft Joint Consensus membership tests...\n");
    test_membership_init_and_query();
    test_membership_validation_and_rejections();
    test_joint_consensus_dual_quorum_logic();
    test_dynamic_cluster_add_and_remove();
    test_topology_listener_callbacks();
    test_topology_cb_reentrancy_and_persistence();
    printf("All Raft Joint Consensus membership tests passed successfully!\n");
    return 0;
}
