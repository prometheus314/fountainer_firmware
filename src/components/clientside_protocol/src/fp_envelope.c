// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* fp_envelope.c — wraps a generated message body into the v2.2 wire envelope and
 * classifies received messages by their "type" string. Pure cJSON, no platform
 * dependency; shared by fp_session.c (all senders) and fp_task.c (alert/ota_status).
 * The envelope keys (v, type, serial, ts, msg_id, in_reply_to, auth) are exactly the
 * set fp_auth_body_hash_build strips before hashing — keep both lists in sync. */
#include "fp_envelope.h"

/* fp_envelope_build — assemble the complete wire message around a body.
 *
 * Looks up the message meta (wire version + type name) via fp_msg_meta(); NULL meta
 * (unknown type) deletes body and returns NULL. Adds v/type/ts, then serial, msg_id
 * and in_reply_to when non-NULL, and finally MOVES every child of body into the
 * message (body is consumed and deleted — callers must not touch it afterwards).
 * The returned object is unsigned; sign_c2s (fp_session.c) adds "auth" later.
 * Called by: fp_session.c (hello, ota_check, heartbeat, dp_report, replies),
 *            fp_task.c (fountain_proto_alert_send, fountain_proto_ota_status_send)
 * Calls: fp_msg_meta (generated fountain_msgs.c), cJSON_DetachItemViaPointer
 * Related: fp_auth_body_hash_build (ENVELOPE key list), fp_now_ms (ts source)
 */
cJSON *fp_envelope_build(fp_msg_type_t type, cJSON *body,
                         const char *serial, const char *msg_id,
                         const char *in_reply_to, int64_t ts) {
    const fp_msg_meta_t *meta = fp_msg_meta(type);
    if (!meta) { cJSON_Delete(body); return NULL; }

    cJSON *msg = cJSON_CreateObject();
    if (!msg) { cJSON_Delete(body); return NULL; }
    cJSON_AddNumberToObject(msg, "v", meta->wire);
    cJSON_AddStringToObject(msg, "type", meta->name);
    cJSON_AddNumberToObject(msg, "ts", (double)ts);
    if (serial)      cJSON_AddStringToObject(msg, "serial", serial);
    if (msg_id)      cJSON_AddStringToObject(msg, "msg_id", msg_id);
    if (in_reply_to) cJSON_AddStringToObject(msg, "in_reply_to", in_reply_to);

    /* Move the body fields into the message (relocate). */
    if (body) {
        cJSON *child = body->child;
        while (child) {
            cJSON *next = child->next;
            cJSON_DetachItemViaPointer(body, child);
            /* A child that cannot be attached (out of memory for the key copy,
             * or a nameless child of a non-object body) is no longer owned by
             * anyone after the detach — free it instead of leaking it. */
            if (!cJSON_AddItemToObject(msg, child->string, child))
                cJSON_Delete(child);
            child = next;
        }
        cJSON_Delete(body);
    }
    return msg;
}

/* fp_envelope_type — classify a parsed inbound message by its "type" field.
 *
 * Returns FP_MSG_COUNT when the field is missing, not a string, or not a known
 * type name (fp_msg_type_from_name). Direction/auth rules are NOT checked here —
 * fp_session_message_handle applies them per case.
 * Called by: fp_session_message_handle
 * Calls: fp_msg_type_from_name (generated fountain_msgs.c)
 */
fp_msg_type_t fp_envelope_type(const cJSON *msg) {
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(msg, "type");
    if (!cJSON_IsString(t)) return FP_MSG_COUNT;
    return fp_msg_type_from_name(t->valuestring);
}
