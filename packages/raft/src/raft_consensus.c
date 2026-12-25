/**
 * @file raft_consensus.c
 * @brief Raft consensus state machine, randomized elections, UDP RPC transport,
 *        log replication, and state-machine apply loop.
 * @copyright MIT License
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32) || defined(__CYGWIN__)
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "raft_internal.h"
#include "common/raft_port.h"

#define RAFT_MAX_ENTRIES_PER_AE 32U
#ifndef CSILK_RAFT_MTU_BYTES
#define CSILK_RAFT_MTU_BYTES 1400U /* Safe for 1500B Ethernet MTU, no IP fragmentation */
#endif
#define RAFT_AE_SAFE_MTU_BYTES CSILK_RAFT_MTU_BYTES

static uint32_t
raft_rng_next(uint32_t* state)
{
    uint32_t x = *state;
    if (x == 0) {
        x = 0x9E3779B9U;
    }
    x ^= x << 13U;
    x ^= x >> 17U;
    x ^= x << 5U;
    *state = x;
    return x;
}

uint64_t
_raft_pick_timeout_locked(csilk_raft_node_t* node)
{
    uint64_t min_ms = node->config.election_timeout_min_ms;
    uint64_t max_ms = node->config.election_timeout_max_ms;
    if (max_ms <= min_ms) {
        return min_ms;
    }
    uint64_t span = max_ms - min_ms + 1ULL;
    /* Keep the modulus in [1, UINT32_MAX]: a span that truncates to 0 in
     * 32 bits (or wraps to 0) would be a division by zero. */
    if (span == 0 || span > UINT32_MAX) {
        span = UINT32_MAX;
    }
    return min_ms + (uint64_t)(raft_rng_next(&node->rng_state) % (uint32_t)span);
}

static size_t
raft_cluster_majority_locked(const csilk_raft_node_t* node)
{
    size_t total = node->config.cluster_size;
    if (total < node->peer_count + 1U) {
        total = node->peer_count + 1U;
    }
    if (total == 0) {
        total = 1;
    }
    return (total / 2U) + 1U;
}

static int
raft_ensure_peer_resolved_locked(csilk_raft_peer_t* peer)
{
    if (peer->addr_resolved) {
        return 0;
    }
    char     host[128];
    uint16_t port = 0;
    if (_raft_parse_host_port(peer->peer_addr, host, sizeof(host), &port) != 0 || port == 0) {
        return -1;
    }
    if (_raft_resolve_ipv4(host, port, 0, &peer->addr_in) != 0) {
        return -1;
    }
    peer->addr_resolved = 1;
    return 0;
}

static csilk_raft_peer_t*
raft_find_peer_locked(csilk_raft_node_t*        node,
                      uint32_t                  peer_num_id,
                      const struct sockaddr_in* src_addr)
{
    char id_buf[32];
    snprintf(id_buf, sizeof(id_buf), "%u", peer_num_id);

    for (size_t i = 0; i < node->peer_count; i++) {
        if (strcmp(node->peers[i].peer_id, id_buf) == 0) {
            return &node->peers[i];
        }
    }

    if (src_addr) {
        for (size_t i = 0; i < node->peer_count; i++) {
            if (raft_ensure_peer_resolved_locked(&node->peers[i]) == 0 &&
                node->peers[i].addr_in.sin_port == src_addr->sin_port &&
                node->peers[i].addr_in.sin_addr.s_addr == src_addr->sin_addr.s_addr) {
                return &node->peers[i];
            }
        }
    }
    return NULL;
}

static int
raft_send_packet_locked(csilk_raft_node_t* node,
                        csilk_raft_peer_t* peer,
                        const uint8_t*     pkt,
                        size_t             pkt_len)
{
    if (node->listen_fd < 0 || !pkt || pkt_len == 0) {
        return -1;
    }
    if (raft_ensure_peer_resolved_locked(peer) != 0) {
        return -1;
    }
    int r = sendto(node->listen_fd,
                   pkt,
                   pkt_len,
                   0,
                   (const struct sockaddr*)&peer->addr_in,
                   sizeof(peer->addr_in));
    if (r < 0 && !csilk_raft_err_recoverable()) {
        /* Network error — back off peer's next_index to trigger resend on
         * the next heartbeat cycle.  This handles UDP packet loss and
         * transient host unreachable conditions without crashing the
         * consensus loop. */
        if (peer->next_index > 1) {
            peer->next_index--;
        }
        return -1;
    }
    return 0;
}

/* Adopt a higher term as follower. The new term (and cleared vote) must be
 * durable before the node acts on it: replying to an RPC at a term that a
 * crash could forget allows a second vote in the same term. On a persistence
 * failure the in-memory state is rolled back and -1 is returned; callers must
 * then drop the triggering RPC without replying. */
static int
raft_step_down_locked(csilk_raft_node_t* node, uint64_t new_term)
{
    /* A peer advertising UINT64_MAX would make the next election's term++
     * wrap to 0: never adopt it. */
    if (new_term == UINT64_MAX) {
        return -1;
    }
    uint64_t          old_term = node->current_term;
    csilk_raft_role_t old_role = node->role;
    char              old_vote[sizeof(node->voted_for)];
    memcpy(old_vote, node->voted_for, sizeof(old_vote));

    node->current_term = new_term;
    node->role = CSILK_RAFT_ROLE_FOLLOWER;
    node->voted_for[0] = '\0';
    if (_raft_wal_save_meta_locked(node) != 0) {
        node->current_term = old_term;
        node->role = old_role;
        memcpy(node->voted_for, old_vote, sizeof(old_vote));
        return -1;
    }
    return 0;
}

/* Re-entrancy guard: a user apply callback that calls back into a public API
 * (which flushes again) must not self-deadlock on apply_mutex. The outer
 * flush loop keeps delivering until it catches up, so the nested call can
 * simply return. */
static _Thread_local const csilk_raft_node_t* t_raft_flushing_node = NULL;

static int
raft_entry_is_conf(const csilk_raft_log_entry_t* ent)
{
    if (!ent->data || ent->len < sizeof(csilk_raft_conf_entry_hdr_t)) {
        return 0;
    }
    uint32_t magic = 0;
    memcpy(&magic, ent->data, sizeof(magic));
    return magic == CSILK_RAFT_CONF_MAGIC;
}

/**
 * @brief Advance the apply cursor after commit_index moved.
 *
 * Without an entry callback last_applied simply follows commit_index. With a
 * callback, last_applied is the index of the last entry actually handed to
 * the state machine: it is advanced one entry at a time by
 * _raft_flush_apply_callbacks() (outside node->mutex), so every committed
 * entry is delivered exactly once and in index order. Here we only flag that
 * delivery is pending.
 */
void
_raft_apply_committed_locked(csilk_raft_node_t* node)
{
    if (!node || node->last_applied >= node->commit_index) {
        return;
    }
    if (node->apply_cb) {
        node->apply_cb_pending = 1;
        return;
    }
    while (node->last_applied < node->commit_index) {
        uint64_t next_idx = node->last_applied + 1ULL;
        if (next_idx <= node->log_base_index) {
            node->last_applied = node->log_base_index;
            continue;
        }
        if (!_raft_log_get_locked(node, next_idx)) {
            break;
        }
        node->last_applied = next_idx;
    }
}

/* Copy the next deliverable committed entry (skipping internal CFG1 entries)
 * and advance last_applied past it. Returns 1 when an entry was copied. */
static int
raft_take_next_entry_locked(csilk_raft_node_t* node,
                            uint64_t*          idx,
                            uint64_t*          term,
                            uint8_t**          data,
                            size_t*            len)
{
    while (node->last_applied < node->commit_index) {
        uint64_t next_idx = node->last_applied + 1ULL;
        if (next_idx <= node->log_base_index) {
            node->last_applied = node->log_base_index;
            continue;
        }
        const csilk_raft_log_entry_t* ent = _raft_log_get_locked(node, next_idx);
        if (!ent) {
            return 0;
        }
        if (!ent->data || raft_entry_is_conf(ent)) {
            /* Internal membership records never reach the user callback. */
            node->last_applied = next_idx;
            continue;
        }
        uint8_t* copy = malloc(ent->len ? ent->len : 1U);
        if (!copy) {
            /* Leave the entry undelivered; a later flush retries it. */
            return 0;
        }
        if (ent->len > 0) {
            memcpy(copy, ent->data, ent->len);
        }
        node->last_applied = next_idx;
        *idx = next_idx;
        *term = ent->term;
        *data = copy;
        *len = ent->len;
        return 1;
    }
    return 0;
}

/**
 * @brief Invoke pending snapshot / entry callbacks outside node->mutex.
 *
 * Must be called after csilk_mutex_unlock(&node->mutex); safe to call
 * unconditionally. Delivery is serialized by node->apply_mutex and always
 * applies a pending snapshot BEFORE any log entry that follows it, then every
 * committed entry in index order.
 */
void
_raft_flush_apply_callbacks(csilk_raft_node_t* node)
{
    if (!node || t_raft_flushing_node == node) {
        return;
    }
    csilk_mutex_lock(&node->apply_mutex);
    const csilk_raft_node_t* prev_flushing = t_raft_flushing_node;
    t_raft_flushing_node = node;

    /* Step A: snapshot first, so later entries apply on top of it. */
    uint64_t                       snap_idx = 0;
    uint64_t                       snap_term = 0;
    uint8_t*                       snap_data = NULL;
    size_t                         snap_len = 0;
    csilk_raft_snapshot_apply_cb_t snap_cb = NULL;
    void*                          user_data = NULL;

    csilk_mutex_lock(&node->mutex);
    if (node->snapshot_apply_cb_pending) {
        node->snapshot_apply_cb_pending = 0;
        snap_idx = node->snapshot_last_index;
        snap_term = node->snapshot_last_term;
        if (node->snapshot_data) {
            snap_len = node->snapshot_len;
            snap_data = malloc(snap_len ? snap_len : 1U);
            if (snap_data && snap_len > 0) {
                memcpy(snap_data, node->snapshot_data, snap_len);
            }
        }
        if (node->last_applied < snap_idx) {
            node->last_applied = snap_idx;
        }
        snap_cb = node->snapshot_apply_cb;
        user_data = node->apply_user_data;
    }
    csilk_mutex_unlock(&node->mutex);
    if (snap_data && snap_cb) {
        snap_cb(snap_idx, snap_term, snap_data, snap_len, user_data);
    }
    free(snap_data);

    /* Step B: committed entries, one at a time, in index order. */
    for (;;) {
        uint64_t idx = 0;
        uint64_t term = 0;
        uint8_t* data = NULL;
        size_t   len = 0;

        csilk_mutex_lock(&node->mutex);
        csilk_raft_apply_cb_t apply_cb = node->apply_cb;
        if (!apply_cb) {
            node->apply_cb_pending = 0;
            _raft_apply_committed_locked(node);
            csilk_mutex_unlock(&node->mutex);
            break;
        }
        if (!raft_take_next_entry_locked(node, &idx, &term, &data, &len)) {
            node->apply_cb_pending = 0;
            csilk_mutex_unlock(&node->mutex);
            break;
        }
        user_data = node->apply_user_data;
        csilk_mutex_unlock(&node->mutex);

        apply_cb(idx, term, data, len, user_data);
        free(data);
    }

    t_raft_flushing_node = prev_flushing;
    csilk_mutex_unlock(&node->apply_mutex);

    /* Topology events queued under node->mutex, delivered lock-free. */
    _raft_flush_topology_events(node);
}

static void
raft_advance_leader_commit_locked(csilk_raft_node_t* node)
{
    for (uint64_t n = node->last_log_index; n > node->commit_index; n--) {
        if (_raft_log_term_at_locked(node, n) != node->current_term) {
            continue;
        }
        if (_raft_membership_is_log_committed_locked(node, n)) {
            node->commit_index = n;
            _raft_apply_committed_locked(node);
            _raft_membership_on_commit_locked(node);
            csilk_cond_broadcast(&node->commit_cond);
            break;
        }
    }
}

static void
raft_send_install_snapshot_to_peer_locked(csilk_raft_node_t* node,
                                          csilk_raft_peer_t* peer,
                                          uint8_t*           tx_buf,
                                          size_t             tx_cap)
{
    if (!node->snapshot_data || node->snapshot_len == 0) {
        return;
    }

    uint64_t offset = peer->snapshot_offset;
    if (offset >= node->snapshot_len) {
        offset = 0;
        peer->snapshot_offset = 0;
    }

    size_t remain = node->snapshot_len - (size_t)offset;
    size_t chunk_len =
        remain > CSILK_RAFT_SNAPSHOT_CHUNK_SIZE ? CSILK_RAFT_SNAPSHOT_CHUNK_SIZE : remain;

    csilk_raft_is_req_t req;
    memset(&req, 0, sizeof(req));
    req.term = node->current_term;
    req.leader_id = node->config.node_id;
    req.last_included_index = node->snapshot_last_index;
    req.last_included_term = node->snapshot_last_term;
    req.total_len = (uint64_t)node->snapshot_len;
    req.offset = offset;
    req.chunk_len = (uint32_t)chunk_len;
    req.done = (offset + chunk_len >= node->snapshot_len) ? 1U : 0U;

    int plen = _raft_rpc_encode_is_req(&req,
                                       node->snapshot_data + offset,
                                       tx_buf + sizeof(csilk_raft_hdr_t),
                                       tx_cap - sizeof(csilk_raft_hdr_t));
    if (plen < 0) {
        return;
    }
    if (_csilk_raft_rpc_encode_hdr(CSILK_RAFT_MSG_INSTALL_SNAPSHOT_REQ,
                                   node->current_term,
                                   (uint32_t)plen,
                                   tx_buf,
                                   tx_cap) < 0) {
        return;
    }
    raft_send_packet_locked(node, peer, tx_buf, sizeof(csilk_raft_hdr_t) + (size_t)plen);
}

void
_raft_broadcast_append_entries_locked(csilk_raft_node_t* node)
{
    if (!node || node->role != CSILK_RAFT_ROLE_LEADER) {
        return;
    }
    node->last_broadcast_time = _csilk_raft_now_ms();
    if (node->listen_fd < 0 || node->peer_count == 0) {
        return;
    }

    uint8_t* tx_buf = malloc(CSILK_RAFT_RPC_MAX_PACKET);
    if (!tx_buf) {
        return;
    }

    for (size_t i = 0; i < node->peer_count; i++) {
        csilk_raft_peer_t* peer = &node->peers[i];
        if (peer->next_index == 0) {
            peer->next_index = 1;
        }

        if (peer->next_index <= node->log_base_index && node->snapshot_data &&
            node->snapshot_len > 0) {
            raft_send_install_snapshot_to_peer_locked(
                node, peer, tx_buf, CSILK_RAFT_RPC_MAX_PACKET);
            continue;
        }

        uint64_t prev_idx = peer->next_index - 1ULL;
        if (prev_idx < node->log_base_index) {
            prev_idx = node->log_base_index;
        }
        uint64_t prev_term = _raft_log_term_at_locked(node, prev_idx);

        size_t start_pos = 0;
        if (prev_idx + 1ULL > node->log_base_index) {
            start_pos = (size_t)(prev_idx + 1ULL - node->log_base_index - 1ULL);
        }

        size_t count = 0;
        size_t est_bytes = sizeof(csilk_raft_hdr_t) + sizeof(csilk_raft_ae_req_t);
        while (start_pos + count < node->entry_count && count < RAFT_MAX_ENTRIES_PER_AE) {
            size_t ent_wire =
                sizeof(uint64_t) * 2U + sizeof(uint32_t) + node->entries[start_pos + count].len;
            if (est_bytes + ent_wire > RAFT_AE_SAFE_MTU_BYTES && count > 0) {
                break;
            }
            if (est_bytes + ent_wire > CSILK_RAFT_RPC_MAX_PACKET) {
                break;
            }
            est_bytes += ent_wire;
            count++;
        }

        csilk_raft_ae_req_t ae;
        memset(&ae, 0, sizeof(ae));
        ae.term = node->current_term;
        ae.leader_id = node->config.node_id;
        ae.prev_log_index = prev_idx;
        ae.prev_log_term = prev_term;
        ae.leader_commit = node->commit_index;
        ae.entry_count = (uint32_t)count;

        const csilk_raft_log_entry_t* slice = (count > 0) ? &node->entries[start_pos] : NULL;
        int plen = _raft_rpc_encode_ae_req(&ae,
                                           slice,
                                           count,
                                           tx_buf + sizeof(csilk_raft_hdr_t),
                                           CSILK_RAFT_RPC_MAX_PACKET - sizeof(csilk_raft_hdr_t));
        if (plen < 0) {
            continue;
        }
        if (_csilk_raft_rpc_encode_hdr(CSILK_RAFT_MSG_APPEND_ENTRIES_REQ,
                                       node->current_term,
                                       (uint32_t)plen,
                                       tx_buf,
                                       CSILK_RAFT_RPC_MAX_PACKET) < 0) {
            continue;
        }
        raft_send_packet_locked(node, peer, tx_buf, sizeof(csilk_raft_hdr_t) + (size_t)plen);
    }

    free(tx_buf);
}

static void
raft_become_leader_locked(csilk_raft_node_t* node)
{
    node->role = CSILK_RAFT_ROLE_LEADER;
    for (size_t i = 0; i < node->peer_count; i++) {
        node->peers[i].next_index = node->last_log_index + 1ULL;
        node->peers[i].match_index = 0;
        node->peers[i].snapshot_offset = 0;
    }
    _raft_broadcast_append_entries_locked(node);
}

void
_raft_start_election_locked(csilk_raft_node_t* node, uint64_t now_ms)
{
    if (node->current_term == UINT64_MAX) {
        return; /* term space exhausted; never wrap */
    }
    uint64_t          old_term = node->current_term;
    csilk_raft_role_t old_role = node->role;
    char              old_vote[sizeof(node->voted_for)];
    memcpy(old_vote, node->voted_for, sizeof(old_vote));

    node->role = CSILK_RAFT_ROLE_CANDIDATE;
    node->current_term++;
    snprintf(node->voted_for, sizeof(node->voted_for), "%u", node->config.node_id);
    node->last_heartbeat_time = now_ms;
    node->election_timeout_ms = _raft_pick_timeout_locked(node);
    if (_raft_wal_save_meta_locked(node) != 0) {
        /* Never campaign in a term (or with a self-vote) that is not
         * durable; retry after the next election timeout. */
        node->current_term = old_term;
        node->role = old_role;
        memcpy(node->voted_for, old_vote, sizeof(old_vote));
        return;
    }

    for (size_t i = 0; i < node->peer_count; i++) {
        node->peers[i].vote_granted = 0;
    }

    if (_raft_membership_is_election_won_locked(node)) {
        raft_become_leader_locked(node);
        return;
    }

    if (node->listen_fd < 0) {
        return;
    }

    csilk_raft_rv_req_t rv;
    memset(&rv, 0, sizeof(rv));
    rv.term = node->current_term;
    rv.candidate_id = node->config.node_id;
    rv.last_log_index = node->last_log_index;
    rv.last_log_term = _raft_log_term_at_locked(node, node->last_log_index);
    snprintf(rv.candidate_str, sizeof(rv.candidate_str), "%u", node->config.node_id);

    uint8_t pkt[sizeof(csilk_raft_hdr_t) + sizeof(csilk_raft_rv_req_t)];
    int     plen = _raft_rpc_encode_rv_req(
        &rv, pkt + sizeof(csilk_raft_hdr_t), sizeof(pkt) - sizeof(csilk_raft_hdr_t));
    if (plen < 0) {
        return;
    }
    if (_csilk_raft_rpc_encode_hdr(
            CSILK_RAFT_MSG_REQUEST_VOTE_REQ, node->current_term, (uint32_t)plen, pkt, sizeof(pkt)) <
        0) {
        return;
    }

    for (size_t i = 0; i < node->peer_count; i++) {
        raft_send_packet_locked(
            node, &node->peers[i], pkt, sizeof(csilk_raft_hdr_t) + (size_t)plen);
    }
}

static int
raft_encode_reply(csilk_raft_msg_type_t msg_type,
                  uint64_t              term,
                  const void*           payload,
                  int                   payload_len,
                  uint8_t*              out_reply,
                  size_t                out_cap,
                  size_t*               out_reply_len)
{
    if (!out_reply || !out_reply_len || payload_len < 0) {
        return -1;
    }
    if (out_cap < sizeof(csilk_raft_hdr_t) + (size_t)payload_len) {
        return -1;
    }
    if (_csilk_raft_rpc_encode_hdr(msg_type, term, (uint32_t)payload_len, out_reply, out_cap) < 0) {
        return -1;
    }
    if (payload_len > 0) {
        memcpy(out_reply + sizeof(csilk_raft_hdr_t), payload, (size_t)payload_len);
    }
    *out_reply_len = sizeof(csilk_raft_hdr_t) + (size_t)payload_len;
    return 0;
}

static void
raft_handle_rv_req_locked(csilk_raft_node_t* node,
                          const uint8_t*     payload,
                          size_t             payload_len,
                          uint8_t*           out_reply,
                          size_t             out_cap,
                          size_t*            out_reply_len)
{
    csilk_raft_rv_req_t req;
    if (_raft_rpc_decode_rv_req(payload, payload_len, &req) != 0) {
        return;
    }

    if (req.term > node->current_term && raft_step_down_locked(node, req.term) != 0) {
        return; /* new term not durable: do not answer */
    }

    csilk_raft_rv_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    resp.term = node->current_term;
    resp.voter_id = node->config.node_id;
    resp.vote_granted = 0;

    if (req.term >= node->current_term) {
        char cand_str[64];
        if (req.candidate_str[0] != '\0') {
            snprintf(cand_str, sizeof(cand_str), "%s", req.candidate_str);
        } else {
            snprintf(cand_str, sizeof(cand_str), "%u", req.candidate_id);
        }

        int      can_vote = (node->voted_for[0] == '\0' || strcmp(node->voted_for, cand_str) == 0);
        uint64_t my_last_term = _raft_log_term_at_locked(node, node->last_log_index);
        int      up_to_date =
            (req.last_log_term > my_last_term) ||
            (req.last_log_term == my_last_term && req.last_log_index >= node->last_log_index);

        if (can_vote && up_to_date) {
            char prev_vote[sizeof(node->voted_for)];
            memcpy(prev_vote, node->voted_for, sizeof(prev_vote));
            snprintf(node->voted_for, sizeof(node->voted_for), "%s", cand_str);
            if (_raft_wal_save_meta_locked(node) != 0) {
                /* A vote that a crash could forget enables a second vote in
                 * the same term: refuse it. */
                memcpy(node->voted_for, prev_vote, sizeof(prev_vote));
            } else {
                node->last_heartbeat_time = _csilk_raft_now_ms();
                resp.vote_granted = 1;
            }
        }
    }

    uint8_t body[sizeof(csilk_raft_rv_resp_t)];
    int     blen = _raft_rpc_encode_rv_resp(&resp, body, sizeof(body));
    (void)raft_encode_reply(CSILK_RAFT_MSG_REQUEST_VOTE_RESP,
                            node->current_term,
                            body,
                            blen,
                            out_reply,
                            out_cap,
                            out_reply_len);
}

static void
raft_handle_rv_resp_locked(csilk_raft_node_t*        node,
                           const uint8_t*            payload,
                           size_t                    payload_len,
                           const struct sockaddr_in* src_addr)
{
    csilk_raft_rv_resp_t resp;
    if (_raft_rpc_decode_rv_resp(payload, payload_len, &resp) != 0) {
        return;
    }

    if (resp.term > node->current_term) {
        (void)raft_step_down_locked(node, resp.term);
        return;
    }

    if (node->role != CSILK_RAFT_ROLE_CANDIDATE || resp.term != node->current_term ||
        !resp.vote_granted) {
        return;
    }

    csilk_raft_peer_t* peer = raft_find_peer_locked(node, resp.voter_id, src_addr);
    if (peer) {
        peer->vote_granted = 1;
    }

    if (_raft_membership_is_election_won_locked(node)) {
        raft_become_leader_locked(node);
    }
}

static void
raft_handle_ae_req_locked(csilk_raft_node_t* node,
                          const uint8_t*     payload,
                          size_t             payload_len,
                          uint8_t*           out_reply,
                          size_t             out_cap,
                          size_t*            out_reply_len)
{
    csilk_raft_ae_req_t     req;
    csilk_raft_log_entry_t* entries = NULL;
    size_t                  entry_count = 0;
    if (_raft_rpc_decode_ae_req(payload, payload_len, &req, &entries, &entry_count) != 0) {
        return;
    }

    if (req.term > node->current_term && raft_step_down_locked(node, req.term) != 0) {
        for (size_t i = 0; i < entry_count; i++) {
            free(entries[i].data);
        }
        free(entries);
        return; /* new term not durable: do not answer */
    }

    csilk_raft_ae_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    resp.term = node->current_term;
    resp.follower_id = node->config.node_id;
    resp.success = 0;

    if (req.term < node->current_term) {
        goto send_reply;
    }

    if (node->role != CSILK_RAFT_ROLE_FOLLOWER) {
        node->role = CSILK_RAFT_ROLE_FOLLOWER;
    }
    node->last_heartbeat_time = _csilk_raft_now_ms();

    if (req.prev_log_index > node->last_log_index) {
        resp.conflict_index = node->last_log_index + 1ULL;
        resp.conflict_term = 0;
        goto send_reply;
    }

    /* Entry indices are implied by prev_log_index; the wire index field is
     * only cross-checked. Guard the arithmetic against wrap-around. */
    if (entry_count > 0 && req.prev_log_index > UINT64_MAX - (uint64_t)entry_count) {
        goto send_reply;
    }
    for (size_t i = 0; i < entry_count; i++) {
        uint64_t expected = req.prev_log_index + 1ULL + (uint64_t)i;
        if (entries[i].index != 0 && entries[i].index != expected) {
            goto send_reply; /* inconsistent batch: never append out of place */
        }
    }

    /* prev_log_index inside our compacted prefix: the term check below is
     * skipped, so verify the batch agrees with our snapshot base instead. */
    if (req.prev_log_index < node->log_base_index) {
        uint64_t off = node->log_base_index - req.prev_log_index; /* 1-based */
        if (off <= (uint64_t)entry_count && entries[off - 1U].term != node->log_base_term) {
            resp.conflict_index = node->log_base_index + 1ULL;
            goto send_reply;
        }
    }

    if (req.prev_log_index >= node->log_base_index && req.prev_log_index > 0) {
        uint64_t local_prev_term = _raft_log_term_at_locked(node, req.prev_log_index);
        if (local_prev_term != req.prev_log_term) {
            uint64_t first_idx = req.prev_log_index;
            while (first_idx > node->log_base_index + 1ULL &&
                   _raft_log_term_at_locked(node, first_idx - 1ULL) == local_prev_term) {
                first_idx--;
            }
            resp.conflict_term = local_prev_term;
            resp.conflict_index = first_idx;
            goto send_reply;
        }
    }

    for (size_t i = 0; i < entry_count; i++) {
        uint64_t idx = req.prev_log_index + 1ULL + (uint64_t)i;
        if (idx <= node->log_base_index) {
            continue;
        }
        if (idx <= node->last_log_index) {
            uint64_t existing_term = _raft_log_term_at_locked(node, idx);
            if (existing_term == entries[i].term) {
                continue;
            }
            if (_raft_wal_truncate_from_locked(node, idx) != 0) {
                goto send_reply;
            }
        }
        if (idx != node->last_log_index + 1ULL) {
            goto send_reply;
        }
        if (_raft_wal_append_locked(node, entries[i].term, entries[i].data, entries[i].len, NULL) !=
            0) {
            goto send_reply;
        }
        _raft_membership_apply_entry_locked(node, idx, entries[i].data, entries[i].len);
    }

    uint64_t match_up_to = req.prev_log_index + (uint64_t)entry_count;
    if (match_up_to < node->log_base_index) {
        match_up_to = node->log_base_index;
    }

    if (req.leader_commit > node->commit_index) {
        uint64_t new_commit = req.leader_commit < match_up_to ? req.leader_commit : match_up_to;
        if (new_commit > node->commit_index) {
            node->commit_index = new_commit;
            _raft_apply_committed_locked(node);
            _raft_membership_on_commit_locked(node);
            csilk_cond_broadcast(&node->commit_cond);
        }
    }

    resp.success = 1;
    resp.match_index = match_up_to;

send_reply:
    for (size_t i = 0; i < entry_count; i++) {
        free(entries[i].data);
    }
    free(entries);

    uint8_t body[sizeof(csilk_raft_ae_resp_t)];
    int     blen = _raft_rpc_encode_ae_resp(&resp, body, sizeof(body));
    (void)raft_encode_reply(CSILK_RAFT_MSG_APPEND_ENTRIES_RESP,
                            node->current_term,
                            body,
                            blen,
                            out_reply,
                            out_cap,
                            out_reply_len);
}

static void
raft_handle_ae_resp_locked(csilk_raft_node_t*        node,
                           const uint8_t*            payload,
                           size_t                    payload_len,
                           const struct sockaddr_in* src_addr)
{
    csilk_raft_ae_resp_t resp;
    if (_raft_rpc_decode_ae_resp(payload, payload_len, &resp) != 0) {
        return;
    }

    if (resp.term > node->current_term) {
        (void)raft_step_down_locked(node, resp.term);
        return;
    }

    if (node->role != CSILK_RAFT_ROLE_LEADER || resp.term != node->current_term) {
        return;
    }

    csilk_raft_peer_t* peer = raft_find_peer_locked(node, resp.follower_id, src_addr);
    if (!peer) {
        return;
    }

    if (resp.success) {
        if (resp.match_index > peer->match_index) {
            peer->match_index = resp.match_index;
        }
        peer->next_index = peer->match_index + 1ULL;
        raft_advance_leader_commit_locked(node);
    } else {
        if (resp.conflict_index > 0) {
            peer->next_index = resp.conflict_index;
        } else if (peer->next_index > 1) {
            peer->next_index--;
        }
        /* A delayed/out-of-order rejection must not rewind progress the
         * follower already acknowledged. */
        if (peer->next_index <= peer->match_index) {
            peer->next_index = peer->match_index + 1ULL;
        }
        if (peer->next_index <= node->log_base_index) {
            peer->snapshot_offset = 0;
        }
    }
}

static void
raft_handle_is_req_locked(csilk_raft_node_t*        node,
                          const uint8_t*            payload,
                          size_t                    payload_len,
                          const struct sockaddr_in* src_addr,
                          uint8_t*                  out_reply,
                          size_t                    out_cap,
                          size_t*                   out_reply_len)
{
    csilk_raft_is_req_t req;
    const uint8_t*      chunk = NULL;
    if (_raft_rpc_decode_is_req(payload, payload_len, &req, &chunk) != 0) {
        return;
    }

    /* InstallSnapshot replaces the whole state machine: only accept it from
     * a known cluster peer (when peers are configured). Chunk geometry is
     * validated below before any byte is copied. */
    if (node->peer_count > 0 && !raft_find_peer_locked(node, req.leader_id, src_addr)) {
        return;
    }

    if (req.term > node->current_term && raft_step_down_locked(node, req.term) != 0) {
        return; /* new term not durable: do not answer */
    }

    csilk_raft_is_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    resp.term = node->current_term;
    resp.follower_id = node->config.node_id;
    resp.success = 0;

    if (req.term < node->current_term || req.total_len == 0 ||
        req.total_len > CSILK_RAFT_MAX_FRAME_DATA) {
        goto send_reply;
    }

    if (node->role != CSILK_RAFT_ROLE_FOLLOWER) {
        node->role = CSILK_RAFT_ROLE_FOLLOWER;
    }
    node->last_heartbeat_time = _csilk_raft_now_ms();

    /* Stale snapshot: everything up to commit_index / last_applied is already
     * committed here, so installing an older snapshot would roll the state
     * machine back. Ack it so the leader moves on to AppendEntries. */
    if (req.last_included_index <= node->snapshot_last_index ||
        req.last_included_index <= node->commit_index ||
        req.last_included_index <= node->last_applied) {
        resp.success = 1;
        resp.next_offset = req.total_len;
        goto send_reply;
    }

    /* A chunk of a different snapshot than the one being reassembled (the
     * leader took a newer snapshot mid-transfer): drop the partial buffer and
     * ask for offset 0, otherwise the leader retries the same non-zero offset
     * forever. */
    if (req.offset != 0 && node->snap_rx_buf &&
        (req.last_included_index != node->snap_rx_index ||
         req.total_len != (uint64_t)node->snap_rx_total)) {
        free(node->snap_rx_buf);
        node->snap_rx_buf = NULL;
        node->snap_rx_total = 0;
        node->snap_rx_received = 0;
        node->snap_rx_index = 0;
        node->snap_rx_term = 0;
        resp.next_offset = 0;
        goto send_reply;
    }

    if (req.offset == 0) {
        free(node->snap_rx_buf);
        node->snap_rx_buf = NULL;
        node->snap_rx_total = 0;
        node->snap_rx_received = 0;
        node->snap_rx_index = 0;
        node->snap_rx_term = 0;

        /* Allocate incrementally as chunks arrive instead of trusting the
         * advertised total_len up front (a single spoofed packet could
         * otherwise force a 64 MiB allocation). */
        size_t first = req.chunk_len > CSILK_RAFT_SNAPSHOT_CHUNK_SIZE ? (size_t)req.chunk_len
                                                                      : CSILK_RAFT_SNAPSHOT_CHUNK_SIZE;
        if ((uint64_t)first > req.total_len) {
            first = (size_t)req.total_len;
        }
        node->snap_rx_buf = malloc(first);
        if (!node->snap_rx_buf) {
            goto send_reply;
        }
        node->snap_rx_cap = first;
        node->snap_rx_total = (size_t)req.total_len;
        node->snap_rx_index = req.last_included_index;
        node->snap_rx_term = req.last_included_term;
    }

    if (!node->snap_rx_buf || req.last_included_index != node->snap_rx_index ||
        req.total_len != (uint64_t)node->snap_rx_total ||
        req.offset != (uint64_t)node->snap_rx_received || req.offset > req.total_len ||
        (uint64_t)req.chunk_len > req.total_len - req.offset) {
        resp.next_offset = (uint64_t)node->snap_rx_received;
        goto send_reply;
    }

    if (req.chunk_len > 0 && chunk) {
        size_t need = (size_t)req.offset + (size_t)req.chunk_len;
        if (need > node->snap_rx_cap) {
            size_t new_cap = node->snap_rx_cap ? node->snap_rx_cap : CSILK_RAFT_SNAPSHOT_CHUNK_SIZE;
            while (new_cap < need) {
                new_cap = (new_cap > node->snap_rx_total / 2U) ? node->snap_rx_total : new_cap * 2U;
            }
            uint8_t* grown = realloc(node->snap_rx_buf, new_cap);
            if (!grown) {
                resp.next_offset = (uint64_t)node->snap_rx_received;
                goto send_reply;
            }
            node->snap_rx_buf = grown;
            node->snap_rx_cap = new_cap;
        }
        memcpy(node->snap_rx_buf + req.offset, chunk, req.chunk_len);
        node->snap_rx_received += req.chunk_len;
    }

    resp.success = 1;
    resp.next_offset = (uint64_t)node->snap_rx_received;

    if (req.done && node->snap_rx_received == node->snap_rx_total) {
        if (_raft_snapshot_install_locked(node,
                                          node->snap_rx_index,
                                          node->snap_rx_term,
                                          node->snap_rx_buf,
                                          node->snap_rx_total) != 0) {
            resp.success = 0;
        } else {
            if (node->last_applied < node->snap_rx_index) {
                node->last_applied = node->snap_rx_index;
            }
            if (node->snapshot_apply_cb && node->snapshot_data) {
                /* Defer the snapshot callback: record the pending flag so the
                 * caller can invoke snapshot_apply_cb AFTER releasing mutex. */
                node->snapshot_apply_cb_pending = 1;
            }
            csilk_cond_broadcast(&node->commit_cond);
        }
        free(node->snap_rx_buf);
        node->snap_rx_buf = NULL;
        node->snap_rx_total = 0;
        node->snap_rx_received = 0;
        node->snap_rx_index = 0;
        node->snap_rx_term = 0;
    }

send_reply:
    {
        uint8_t body[sizeof(csilk_raft_is_resp_t)];
        int     blen = _raft_rpc_encode_is_resp(&resp, body, sizeof(body));
        (void)raft_encode_reply(CSILK_RAFT_MSG_INSTALL_SNAPSHOT_RESP,
                                node->current_term,
                                body,
                                blen,
                                out_reply,
                                out_cap,
                                out_reply_len);
    }
}

static void
raft_handle_is_resp_locked(csilk_raft_node_t*        node,
                           const uint8_t*            payload,
                           size_t                    payload_len,
                           const struct sockaddr_in* src_addr)
{
    csilk_raft_is_resp_t resp;
    if (_raft_rpc_decode_is_resp(payload, payload_len, &resp) != 0) {
        return;
    }

    if (resp.term > node->current_term) {
        (void)raft_step_down_locked(node, resp.term);
        return;
    }

    if (node->role != CSILK_RAFT_ROLE_LEADER || resp.term != node->current_term) {
        return;
    }

    csilk_raft_peer_t* peer = raft_find_peer_locked(node, resp.follower_id, src_addr);
    if (!peer) {
        return;
    }

    if (resp.success) {
        peer->snapshot_offset = resp.next_offset;
        if (peer->snapshot_offset >= node->snapshot_len) {
            peer->snapshot_offset = 0;
            if (node->snapshot_last_index > peer->match_index) {
                peer->match_index = node->snapshot_last_index;
            }
            peer->next_index = node->snapshot_last_index + 1ULL;
        }
    } else {
        peer->snapshot_offset = resp.next_offset;
    }
}

int
_raft_handle_rpc_packet(csilk_raft_node_t*        node,
                        const uint8_t*            pkt,
                        size_t                    pkt_len,
                        const struct sockaddr_in* src_addr,
                        uint8_t*                  out_reply,
                        size_t                    out_cap,
                        size_t*                   out_reply_len)
{
    if (!node || !pkt || pkt_len < sizeof(csilk_raft_hdr_t)) {
        return -1;
    }
    if (out_reply_len) {
        *out_reply_len = 0;
    }

    csilk_raft_hdr_t hdr;
    if (_csilk_raft_rpc_decode_hdr(pkt, pkt_len, &hdr) != 0) {
        return -1;
    }
    if ((size_t)hdr.payload_len > pkt_len - sizeof(csilk_raft_hdr_t)) {
        return -1;
    }

    const uint8_t* payload = pkt + sizeof(csilk_raft_hdr_t);
    size_t         payload_len = (size_t)hdr.payload_len;
    size_t         local_reply_len = 0;

    csilk_mutex_lock(&node->mutex);
    switch ((csilk_raft_msg_type_t)hdr.msg_type) {
    case CSILK_RAFT_MSG_REQUEST_VOTE_REQ:
        raft_handle_rv_req_locked(node, payload, payload_len, out_reply, out_cap, &local_reply_len);
        break;
    case CSILK_RAFT_MSG_REQUEST_VOTE_RESP:
        raft_handle_rv_resp_locked(node, payload, payload_len, src_addr);
        break;
    case CSILK_RAFT_MSG_APPEND_ENTRIES_REQ:
        raft_handle_ae_req_locked(node, payload, payload_len, out_reply, out_cap, &local_reply_len);
        break;
    case CSILK_RAFT_MSG_APPEND_ENTRIES_RESP:
        raft_handle_ae_resp_locked(node, payload, payload_len, src_addr);
        break;
    case CSILK_RAFT_MSG_INSTALL_SNAPSHOT_REQ:
        raft_handle_is_req_locked(
            node, payload, payload_len, src_addr, out_reply, out_cap, &local_reply_len);
        break;
    case CSILK_RAFT_MSG_INSTALL_SNAPSHOT_RESP:
        raft_handle_is_resp_locked(node, payload, payload_len, src_addr);
        break;
    default:
        break;
    }
    csilk_mutex_unlock(&node->mutex);
    _raft_flush_apply_callbacks(node);

    if (out_reply_len) {
        *out_reply_len = local_reply_len;
    }
    return 0;
}
