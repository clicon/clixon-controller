/*
 *
  ***** BEGIN LICENSE BLOCK *****

  Copyright (C) 2023 Olof Hagsand

  This file is part of CLIXON.

  Licensed under the Apache License, Version 2.0 (the "License");
  you may not use this file except in compliance with the License.
  You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

  Unless required by applicable law or agreed to in writing, software
  distributed under the License is distributed on an "AS IS" BASIS,
  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
  See the License for the specific language governing permissions and
  limitations under the License.

  ***** END LICENSE BLOCK *****
  *
  * Meta-transaction for client/controller/device commit and rollback
  * The state transition is in the base case:
  *   OPEN->EDIT->VALIDATE->WAIT*->COMMIT->OPEN
  * where all devices must enter WAIT before any can proceed to COMMIT
  *
  * This leads to the following algorithm of when a device enters a EDIT/VALIDATE state:
  * 1. The device has failed
  * 1.1 The error is "recoverable" (eg validate fail)
  * --> 1.1.1 Trigger DISCARD of the device
  * 1.2 The error is not recoverable,
  * --> 1.2.1 close the device
  * --> 1.2.2 Leave transaction
  * --> 1.2.3 If no devices left in transaction, mark as OK
  * 1.3 Further, if the transition is not in an error state
  * --> 1.3.1 Set transition in error state
  * If >= WAIT state
  * --> 1.3.2 For all other devices in WAIT state trigger DISCARD
  *
  * 2. The device is OK (so far)
  * 2.1 The transaction is in an error state
  * If >= WAIT
  * --> 2.1.1 Trigger DISCARD of the device
  * 2.2 The transaction is OK
  * 2.2.1 IF IN VALIDATE:
  * 2.2.1.1 All devices are in WAIT (none are in EDIT/VALIDATE)
  * --> 2.2.1.1.1 Trigger COMMIT of all devices
  * 2.2.1.2 Some device are in EDIT/VALIDATE
  * --> 2.2.1.2.1 device proceed to next step
  * 2.2.2 IF ENTERING OK
  * --> 2.2.2.1 Leave transaction
  * --> 2.2.2.2 If no devices left in transaction, close transaction (if OK set result=true)
  *
  * There are also unrecoverable errors, such as errors in discard, or commit.
  * 1. A device fails in COMMIT/DISCARD
  *  --> the transition is set in an (unrecoverable) error state
  *  --> All devices are closed?
  *
  * Transactions are created in the following places:
  * 1. In rpc_config_pull
  * 2. In rpc_controller_commit
  * 3. In rpc_connection_change
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <syslog.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <assert.h>
#include <sys/time.h>

/* clicon */
#include <cligen/cligen.h>

/* Clicon library functions. */
#include <clixon/clixon.h>

/* These include signatures for plugin and transaction callbacks. */
#include <clixon/clixon_backend.h>
#include <clixon/banned.h>

/* Controller includes */
#include "controller.h"
#include "controller_lib.h"
#include "controller_device_state.h"
#include "controller_device_send.h"
#include "controller_device_handle.h"
#include "controller_transaction.h"

/*! Set new transaction state and timestamp
 *
 * @param[in]  ct     Transaction
 * @param[in]  state  New state
 * @param[in]  result New result (-1 is dont care, dont set)
 * @retval     0      OK
 */
int
controller_transaction_state_set(controller_transaction *ct,
                                 transaction_state       state,
                                 transaction_result      result)
{
    struct timeval    tv_now;
    struct timeval    tv_diff;
    double            elapsed;
    transaction_state prevstate;

    prevstate = ct->ct_state;
    gettimeofday(&tv_now, NULL);
    timersub(&tv_now, &ct->ct_timestamp, &tv_diff);
    elapsed = (double)tv_diff.tv_sec + (double)tv_diff.tv_usec/1000000.0;
    switch (state) {
    case TS_INIT:
        assert(ct->ct_state != TS_DONE);
        if (ct->ct_state != TS_INIT)
            clixon_debug(CLIXON_DBG_CTRL, "%" PRIu64 " : %s -> %s (%.3fs)",
                         ct->ct_id,
                         transaction_state_int2str(ct->ct_state),
                         transaction_state_int2str(state),
                         elapsed);
        else
            clixon_debug(CLIXON_DBG_CTRL, "%" PRIu64 " : -> %s (%.3fs)",
                         ct->ct_id,
                         transaction_state_int2str(state),
                         elapsed);
        break;
    case TS_ACTIONS:
        clixon_debug(CLIXON_DBG_CTRL, "%" PRIu64 " : %s -> %s (%.3fs)",
                     ct->ct_id,
                     transaction_state_int2str(ct->ct_state),
                     transaction_state_int2str(state),
                     elapsed);
        break;
    case TS_RESOLVED:
        assert(result != -1);
        assert(state != ct->ct_state);
        clixon_debug(CLIXON_DBG_CTRL, "%" PRIu64 " : %s -> %s result: %s (%.3fs)",
                     ct->ct_id,
                     transaction_state_int2str(ct->ct_state),
                     transaction_state_int2str(state),
                     transaction_result_int2str(result),
                     elapsed);
        break;
    case TS_DONE:
        assert(state != ct->ct_state);
        if (result != -1 && result != ct->ct_result)
            clixon_debug(CLIXON_DBG_CTRL, "%" PRIu64 " : %s -> %s result: %s (%.3fs)",
                         ct->ct_id,
                         transaction_state_int2str(ct->ct_state),
                         transaction_state_int2str(state),
                         transaction_result_int2str(result),
                         elapsed);
        else
            clixon_debug(CLIXON_DBG_CTRL, "%" PRIu64 " : %s -> %s (%.3fs)",
                         ct->ct_id,
                         transaction_state_int2str(ct->ct_state),
                         transaction_state_int2str(state),
                         elapsed);
    }
    ct->ct_state = state;
    if (result != -1 &&
        (state == TS_RESOLVED || state == TS_DONE))
        ct->ct_result = result;
    ct->ct_timestamp = tv_now;
    /* Notify clients (eg CLI) of transaction-state progress, to give interactive feedback
     * while a transaction is running.*/
    if (state != prevstate){
        if (controller_transaction_progress_notify(ct->ct_h, ct) < 0)
            return -1;
    }
    return 0;
}

/*! Copy XML to transaction devdata field
 *
 * Add a new device element and children of devdata
 * see notification/device-data
 * @param[in]  ct      Controller transaction
 * @param[in]  name    Device name
 * @param[in]  xmsg    XML tree, copied
 * @param[out] cberr   Error, free with cbuf_err (retval = 0)
 * @retval     1       OK
 * @retval     0       Failed: error in cberr
 * @retval    -1       Error
 * @see  controller_transaction_notify where devdata is sent
 */
int
transaction_devdata_add(clixon_handle           h,
                        controller_transaction *ct,
                        char                   *name,
                        cxobj                  *xmsg,
                        cbuf                  **cberr)
{
    int        retval = -1;
    cxobj     *xdata;
    cxobj     *xc;
    cxobj     *xa;
    cxobj     *xc1;
    yang_stmt *yspec0;
    yang_stmt *ydevs;
    cxobj     *xerr = NULL;
    cbuf      *cb = NULL;
    cvec      *nsc = NULL;
    int        ix;
    cbuf      *cbxp = NULL;
    int        ret;

    if (ct->ct_devdata == NULL){
        if ((ct->ct_devdata = xml_new("devices", NULL, CX_ELMNT)) == NULL)
            goto done;
        if ((xa = xml_new("xmlns", ct->ct_devdata, CX_ATTR)) == NULL)
            goto done;
        if (xml_value_set(xa, CONTROLLER_NAMESPACE) < 0)
            goto done;
        if ((yspec0 = clicon_dbspec_yang(h)) == NULL){
            clixon_err(OE_FATAL, 0, "No DB_SPEC");
            goto done;
        }
        if (yang_abs_schema_nodeid(yspec0, "/ctrl:device-rpc-result/output/devices", &ydevs) < 0)
            goto done;
        if (ydevs == NULL){
            if ((cb = cbuf_new()) == NULL){
                clixon_err(OE_UNIX, errno, "cbuf_new");
                goto done;
            }
            cprintf(cb, "No YANG found in rpc controller-transaction/devices");
            if (cberr){
                *cberr = cb;
                cb = NULL;
            }
            goto failed;
        }
        xml_spec_set(ct->ct_devdata, ydevs);
    }
    if ((ret = clixon_xml_parse_va(YB_PARENT, NULL, &ct->ct_devdata, &xerr,
                                   "<devdata><name>%s</name><data/></devdata>", name)) < 0)
        goto done;
    if (ret == 0){
        if ((cb = cbuf_new()) == NULL){
            clixon_err(OE_UNIX, errno, "cbuf_new");
            goto done;
        }
        if (netconf_err2cb(h, xml_find_type(xerr, NULL, "rpc-error", CX_ELMNT), cb) < 0)
            goto done;
        if (cberr){
            *cberr = cb;
            cb = NULL;
        }
        goto failed;
    }
    if ((cbxp = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cbxp, "devdata[name=");
    if (xpath_literal_encode(cbxp, name, 1) < 0){
        goto done;
    }
    cprintf(cbxp, "]/data");
    xdata = xpath_first(ct->ct_devdata, NULL, "%s", cbuf_get(cbxp));
    if (xdata == NULL){
        clixon_err(OE_XML, 0, "devdata not found");
        goto done;
    }
    ix = 0;
    while ((xc = xml_child_iter(xmsg, &ix, CX_ELMNT)) != NULL) {
        /* get all inherited namespaces and add them after dup and add to new parent */
        if (xml_nsctx_node(xc, &nsc) < 0)
            goto done;
        if ((xc1 = xml_dup(xc)) == NULL)
            goto done;
        if ((xml_addsub(xdata, xc1)) < 0)
            goto done;
        if (xmlns_set_all(xc1, nsc) < 0)
            goto done;
        if (nsc){
            cvec_free(nsc);
            nsc = NULL;
        }
    }
    retval = 1;
 done:
    if (cbxp)
        cbuf_free(cbxp);
    if (nsc)
        cvec_free(nsc);
    if (cb)
        cbuf_free(cb);
    if (xerr)
        xml_free(xerr);
    return retval;
 failed:
    retval = 0;
    goto done;
}

/*! Grouping of handle and NETCONF notification message to use in event callback
 */
struct notify_async {
    clixon_handle na_h;
    cbuf         *na_cb;
    const char   *na_stream;
};

/*! Send notification asynchronously
 *
 * @param[in]  fd   Dummy
 * @param[in]  arg  Cast to notify_async that holds handle netconf cbuf that needs freeing
 */
static int
transaction_notify_async(int   fd,
                         void *arg)
{
    int                  retval = -1;
    struct notify_async *na = (struct notify_async *)arg;

    if (stream_notify(na->na_h, na->na_stream, "%s", cbuf_get(na->na_cb)) < 0)
        goto done;
    retval = 0;
 done:
    if (na->na_cb)
        cbuf_free(na->na_cb);
    free(na);
    return retval;
}

/*! A transaction has been completed
 *
 * @param[in]  h      Clixon handle
 * @param[in]  ct     Controller transaction
 * @param[in]  result 0:error, 1:success
 * @retval     0      OK
 * @retval    -1      Error
 * @note  Extra logic to spawn notification message asynchronously
 */
int
controller_transaction_notify(clixon_handle           h,
                              controller_transaction *ct)
{
    int                  retval = -1;
    cbuf                *cb = NULL;
    struct timeval       t;
    struct notify_async *na = NULL;

    if (ct->ct_state == TS_INIT){
        clixon_err(OE_CFG, EINVAL, "Transaction notify sent in state INIT");
        goto done;
    }
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    clixon_debug(CLIXON_DBG_CTRL, "tid:%" PRIu64 ", result:%s origin:%s reason:%s",
                 ct->ct_id,
                 transaction_result_int2str(ct->ct_result),
                 ct->ct_origin?ct->ct_origin:"",
                 ct->ct_reason?ct->ct_reason:"");
    cprintf(cb, "<controller-transaction xmlns=\"%s\">", CONTROLLER_NAMESPACE);
    cprintf(cb, "<tid>%" PRIu64  "</tid>", ct->ct_id);
    if (ct->ct_username)
        cprintf(cb, "<username>%s</username>", ct->ct_username);
    cprintf(cb, "<result>%s</result>", transaction_result_int2str(ct->ct_result));
    if (ct->ct_origin)
        cprintf(cb, "<origin>%s</origin>", ct->ct_origin);
    if (ct->ct_reason){
        cprintf(cb, "<reason>");
        if (xml_chardata_cbuf_append(cb, 0, ct->ct_reason) < 0)
            goto done;
        cprintf(cb, "</reason>");
    }
    cprintf(cb, "</controller-transaction>");
    /* This is set in from-client rpc call, which means it is synchronous */
    if (clicon_data_int_get(h, "clixon-client-rpc") == 1){
        gettimeofday(&t, NULL);
        if ((na = malloc(sizeof(*na))) == NULL){
            clixon_err(OE_UNIX, errno, "malloc");
            goto done;
        }
        na->na_h = h;
        na->na_cb = cb;
        na->na_stream = "controller-transaction";
        clixon_event_reg_timeout(t, transaction_notify_async, na, "transaction-notify");
        cb = NULL;
    }
    else if (stream_notify(h, "controller-transaction", "%s", cbuf_get(cb)) < 0)
        goto done;
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Send transaction progress information to clients (eg CLI)
 *
 * Sent whenever there is new progress to report on an ongoing transaction: either the
 * transaction-state changes (see controller_transaction_state_set()), or the connection
 * state of a device that is part of the transaction changes (see
 * device_handle_conn_state_set()). Used by clients to give interactive feedback while a
 * transaction (eg connect/pull/commit/rpc) is running.
 * All devices that are (or were) part of the transaction are listed with their current
 * connection state. A device that has left the transaction (reached a terminal state) is
 * additionally marked with its result, so clients can count how many devices are already finished
 * vs still in progress.
 * Each notification is a point-in-time snapshot: a device conn-state may briefly lag a
 * transaction-state change. This is cosmetic; the final controller-transaction notification is authoritative.
 * @param[in]  h   Clixon handle
 * @param[in]  ct  Controller transaction
 * @retval     0   OK
 * @retval    -1   Error
 * @note  Extra logic to spawn notification message asynchronously
 * @see controller_transaction_notify  for the final transaction result notification
 */
int
controller_transaction_progress_notify(clixon_handle           h,
                                       controller_transaction *ct)
{
    int                  retval = -1;
    cbuf                *cb = NULL;
    struct timeval       t;
    struct notify_async *na = NULL;
    device_handle        dh;
    conn_state           cs;
    cg_var              *cv;
    char                *name;

    if (ct->ct_progress_hold)
        goto ok;
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cb, "<controller-transaction-progress xmlns=\"%s\">", CONTROLLER_NAMESPACE);
    cprintf(cb, "<tid>%" PRIu64  "</tid>", ct->ct_id);
    cprintf(cb, "<state>%s</state>", transaction_state_int2str(ct->ct_state));
    cv = NULL;
    while ((cv = cvec_each(ct->ct_devices_result, cv)) != NULL){
        name = cv_name_get(cv);
        if ((dh = device_handle_find(h, name)) == NULL)
            continue;
        cs = device_handle_conn_state_get(dh);
        cprintf(cb, "<device><name>%s</name><conn-state>%s</conn-state>",
                name, device_state_int2str(cs));
        /* If device left the transaction, report its final result */
        if (device_handle_tid_get(dh) != ct->ct_id)
            cprintf(cb, "<result>%s</result>", transaction_result_int2str(cv_int32_get(cv)));
        cprintf(cb, "</device>");
    }
    cprintf(cb, "</controller-transaction-progress>");
    /* Skip if identical to the previous notification */
    if (ct->ct_progress_last != NULL &&
        strcmp(ct->ct_progress_last, cbuf_get(cb)) == 0){
        goto ok;
    }
    if (ct->ct_progress_last != NULL)
        free(ct->ct_progress_last);
    if ((ct->ct_progress_last = strdup(cbuf_get(cb))) == NULL){
        clixon_err(OE_UNIX, errno, "strdup");
        goto done;
    }
    /* This is set in from-client rpc call, which means it is synchronous: defer sending
     * until after the rpc-reply, same as controller_transaction_notify() does */
    if (clicon_data_int_get(h, "clixon-client-rpc") == 1){
        gettimeofday(&t, NULL);
        if ((na = malloc(sizeof(*na))) == NULL){
            clixon_err(OE_UNIX, errno, "malloc");
            goto done;
        }
        na->na_h = h;
        na->na_cb = cb;
        na->na_stream = "controller-transaction-progress";
        clixon_event_reg_timeout(t, transaction_notify_async, na, "transaction-progress-notify");
        cb = NULL;
    }
    else if (stream_notify(h, "controller-transaction-progress", "%s", cbuf_get(cb)) < 0)
        goto done;
 ok:
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Create new transaction id
 */
static int
transaction_new_id(clixon_handle h,
                   uint64_t     *idp)
{
    int      retval = -1;
    uint64_t id = 0;
    char    *idstr;
    char     idstr0[128];

    if (clicon_data_get(h, "controller-transaction-id", &idstr) < 0){
        id = 1; /* Dont start with 0, since 0 could mean unassigned */
    }
    else {
        if (parse_uint64(idstr, &id, NULL) <= 0)
            goto done;
    }
    if (idp)
        *idp = id;
    /* Increment for next access */
    id++;
    snprintf(idstr0, 128, "%" PRIu64, id);
    if (clicon_data_set(h, "controller-transaction-id", idstr0) < 0)
        goto done;
    retval = 0;
 done:
    return retval;
}

static int controller_transaction_free1(controller_transaction *ct);

/*! Create a new controller-transaction, with a new id and local candidate
 *
 * Failure to create a transaction include:
 * - Candidate is locked
 * - Ongoing transaction: a core transaction (rpc=0) requires that no other transaction is
 *   active, including generic device-rpc ones. A generic device-rpc transaction (rpc=1)
 *   is not blocked by other transactions, and does not block other rpc transactions.
 *   Busy devices are skipped by the rpc itself.
 * @param[in]   h           Clixon handle
 * @param[in]   ce          Client/session entry
 * @param[in]   username    Which user created the transaction
 * @param[in]   description Description of transaction
 * @param[in]   lockdb      If true, lock candidate db, else reuse existing lock if any
 * @param[in]   rpc         If true, generic device-rpc transaction: do not check for active transactions
 * @param[out]  ct          Transaction struct (if retval = 1)
 * @param[out]  reason      Reason for failure. Freed by caller
 * @retval      1           OK
 * @retval      0           Failed
 * @retval     -1           Error
 * @see controller_transaction_state_done
 */
int
controller_transaction_new(clixon_handle            h,
                           client_entry            *ce,
                           char                    *username,
                           char                    *description,
                           int                      lockdb,
                           int                      rpc,
                           controller_transaction **ctp,
                           cbuf                   **cberr)
{
    int                     retval = -1;
    controller_transaction *ct = NULL;
    controller_transaction *ct0;
    client_entry           *ce1;
    controller_transaction *ct_list = NULL;
    size_t                  sz;
    uint32_t                iddb;
    uint32_t                lock_id;
    uint32_t                ceid;
    db_elmnt               *de = NULL;
    char                   *db = NULL;

    clixon_debug(CLIXON_DBG_CTRL|CLIXON_DBG_DETAIL, "");
    if (ctp == NULL){
        clixon_err(OE_PLUGIN, EINVAL, "ctp is NULL");
        goto done;
    }
    ceid = ce->ce_id;
    if (lockdb){
        if (xmldb_find_create(h, "candidate", ceid, &de, &db) < 0)
            goto done;
        if (de == NULL){
            clixon_err(OE_DB, 0, "No candidate struct");
            goto done;
        }
        iddb = xmldb_islocked(h, db);
    }
    else
        iddb = 0;
    /* If no lock create transaction lock else use existing lock */
    if (iddb == 0)
        lock_id = TRANSACTION_CLIENT_ID;
    else if (iddb != ceid || iddb == TRANSACTION_CLIENT_ID){
        assert(iddb != ceid);
        if ((*cberr = cbuf_new()) == NULL){
            clixon_err(OE_UNIX, errno, "cbuf_new");
            goto done;
        }
        if (iddb == TRANSACTION_CLIENT_ID){
            if ((ct0 = controller_transaction_find_bystate(h, 1, TS_DONE)) != NULL){
                ce1 = NULL;
                if (ct0->ct_client_id &&
                    (ce1 = backend_client_find(h, ct0->ct_client_id)) != NULL){
                }
                cprintf(*cberr, "Candidate db is locked by transaction \"%s\" initiated by user:%s with client-id:%d",
                        ct0->ct_description, ct0->ct_username, ct0->ct_client_id);
                if (ce1 && ce1->ce_transport)
                    cprintf(*cberr, " using transport:%s", ce1->ce_transport);
            }
            else
                cprintf(*cberr, "Candidate db is locked by unknown transaction");
        }
        else{
            if ((ce1 = backend_client_find(h, iddb)) != NULL){
                cprintf(*cberr, "Candidate db is locked by user:%s with client-id:%u",
                        ce1->ce_username, iddb);
                if (ce1->ce_transport)
                    cprintf(*cberr, " using transport:%s", ce1->ce_transport);
            }
            else{
                cprintf(*cberr, "Candidate db is locked by %u", iddb);
            }
        }
        goto failed;
    }
    else
        lock_id = 0; /* Reuse existing lock */
    /* Exclusive lock of single active transaction */
    if (clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list) == 0 &&
        (ct = ct_list) != NULL) {
        do {
            if (ct->ct_state != TS_DONE && !rpc){
                if ((*cberr = cbuf_new()) == NULL){
                    clixon_err(OE_UNIX, errno, "cbuf_new");
                    goto done;
                }
                cprintf(*cberr, "Transaction %s is ongoing", ct->ct_description);
                ct = NULL;
                goto failed;
            }
            ct = NEXTQ(controller_transaction *, ct);
        } while (ct && ct != ct_list);
    }
    sz = sizeof(controller_transaction);
    if ((ct = malloc(sz)) == NULL){
        clixon_err(OE_NETCONF, errno, "malloc");
        goto done;
    }
    memset(ct, 0, sz);
    ct->ct_h = h;
    ct->ct_client_id = ceid;
    if (username) {
        if ((ct->ct_username = strdup(username)) == NULL){
            clixon_err(OE_NETCONF, errno, "strdup");
            goto done;
        }
    }
    if (transaction_new_id(h, &ct->ct_id) < 0)
        goto done;
    gettimeofday(&ct->ct_timestamp0, NULL);
    ct->ct_timestamp = ct->ct_timestamp0; /* baseline for elapsed time in controller_transaction_state_set() */
    if (description &&
        (ct->ct_description = strdup(description)) == NULL){
        clixon_err(OE_UNIX, errno, "strdup");
        goto done;
    }
    (void)clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list);
    ADDQ(ct, ct_list);
    clicon_ptr_set(h, "controller-transaction-list", (void*)ct_list);
    if (lock_id && db) {
        if (xmldb_lock(h, db, lock_id) < 0)
            goto done;
        /* user callback */
        if (clixon_plugin_lockdb_all(h, db, 1, lock_id) < 0)
            goto done;
    }
    clixon_debug(CLIXON_DBG_CTRL, "%" PRIu64 " %s", ct->ct_id, ct->ct_description);
    *ctp = ct;
    ct = NULL;
    retval = 1;
 done:
    if (ct)
        controller_transaction_free1(ct);
    return retval;
 failed:
    retval = 0;
    goto done;
}

/*! Free transaction itself
 */
static int
controller_transaction_free1(controller_transaction *ct)
{
    if (ct->ct_username)
        free(ct->ct_username);
    if (ct->ct_description)
        free(ct->ct_description);
    if (ct->ct_origin)
        free(ct->ct_origin);
    if (ct->ct_reason)
        free(ct->ct_reason);
    if (ct->ct_warning)
        free(ct->ct_warning);
    if (ct->ct_progress_last)
        free(ct->ct_progress_last);
    if (ct->ct_sourcedb)
        free(ct->ct_sourcedb);
    if (ct->ct_cvv)
        cvec_free(ct->ct_cvv);
    if (ct->ct_devices)
        cvec_free(ct->ct_devices);
    if (ct->ct_devices_result)
        cvec_free(ct->ct_devices_result);
    if (ct->ct_devices_synced)
        cvec_free(ct->ct_devices_synced);
    if (ct->ct_devdata)
        xml_free(ct->ct_devdata);
    free(ct);
    return 0;
}

/*! Remove and free single controller transaction
 */
int
controller_transaction_free(clixon_handle           h,
                            controller_transaction *ct)
{
    controller_transaction *ct_list = NULL;

    if (clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list) == 0){
        DELQ(ct, ct_list, controller_transaction *);
    }
    return controller_transaction_free1(ct);
}

/*! Free all controller transactions
 *
 * @param[in]  h   Clixon handle
 */
int
controller_transaction_free_all(clixon_handle h)
{
    controller_transaction *ct_list = NULL;
    controller_transaction *ct;

    clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list);
    while ((ct = ct_list) != NULL) {
        DELQ(ct, ct_list, controller_transaction *);
        controller_transaction_free1(ct);
    }
    clicon_ptr_set(h, "controller-transaction-list", (void*)ct_list);
    return 0;
}

/*! Terminate/close transaction, unlock candidate, unmark all devices and notify
 *
 * @param[in]  h      Clixon handle
 * @param[in]  ct     Transaction
 * @param[in]  result Can be -1 for already set
 * @retval     0      OK
 * @retval    -1      Error
 * @see controller_transaction_new
 */
int
controller_transaction_done(clixon_handle           h,
                            controller_transaction *ct,
                            transaction_result      result)
{
    int           retval = -1;
    uint32_t      iddb;
    char         *db = NULL;
    device_handle dh;
    cg_var       *cv;
    cbuf         *cberr = NULL;
    int           ret;

    clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_DETAIL, "");
    /* If any device wrote its pulled config to tmpdev during this transaction
     * merge whatever was successfully pulled into running exactly once, here, before the result is finalized.
     */
    if (ct->ct_device_synced && !ct->ct_pull_transient){
        if ((ret = commit_pulled_devices(h, ct, "tmpdev", &cberr)) < 0)
            goto done;
        if (ret == 0){
            clixon_log(h, LOG_NOTICE, "%s: Failed to commit pulled devices to running: %s",
                      __FUNCTION__, cbuf_get(cberr));
            if (ct->ct_reason == NULL &&
                (ct->ct_reason = strdup(cbuf_get(cberr))) == NULL){
                clixon_err(OE_UNIX, errno, "strdup");
                goto done;
            }
            result = TR_FAILED;
        }
    }
    controller_transaction_state_set(ct, TS_DONE, result);
    if (xmldb_candidate_find(h, "candidate", ct->ct_client_id, NULL, &db) < 0)
        goto done;
    if (db == NULL){
        clixon_debug(CLIXON_DBG_CTRL, "Candidate not found on close");
    }
    else {
        iddb = xmldb_islocked(h, db);
        if (iddb == TRANSACTION_CLIENT_ID){
            if (xmldb_unlock(h, db) < 0)
                goto done;
            /* user callback */
            if (clixon_plugin_lockdb_all(h, db, 0, TRANSACTION_CLIENT_ID) < 0)
                goto done;
        }
    }
    /* Unmark all devices */
    dh = NULL;
    while ((dh = device_handle_each(h, dh)) != NULL){
        if (device_handle_tid_get(dh) == ct->ct_id)
            device_handle_tid_set(dh, 0);
        device_handle_outmsg_set(dh, 1, NULL);
        device_handle_outmsg_set(dh, 2, NULL);
    }
    /* Set warning if transaction succeeded but some devices were skipped */
    if (ct->ct_result == TR_SUCCESS && ct->ct_warning == NULL){
        cv = NULL;
        while ((cv = cvec_each(ct->ct_devices_result, cv)) != NULL){
            if (cv_int32_get(cv) == TR_SKIPPED){
                if ((ct->ct_warning = strdup("Warning: devices skipped")) == NULL){
                    clixon_err(OE_UNIX, errno, "strdup");
                    goto done;
                }
                break;
            }
        }
    }
    /* This should be the only place */
    if (controller_transaction_notify(h, ct) < 0)
        goto done;
    retval = 0;
 done:
    if (cberr)
        cbuf_free(cberr);
    return retval;
}

/*! Find controller transaction given id
 *
 * @param[in]  h     Clixon  handle
 * @param[in]  id    Transaction id
 * @retval     ct    Transaction struct
 * @retval     NULL  Not found
 * @see controller_transaction_find_bystate
 */
controller_transaction *
controller_transaction_find(clixon_handle  h,
                            const uint64_t id)
{
    controller_transaction *ct_list = NULL;
    controller_transaction *ct = NULL;

    if (clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list) == 0 &&
        (ct = ct_list) != NULL) {
        do {
            if (ct->ct_id == id)
                return ct;
            ct = NEXTQ(controller_transaction *, ct);
        } while (ct && ct != ct_list);
    }
    return NULL;
}

/*! Iterate through all controller transactions
 *
 * @param[in]  h     Clixon handle
 * @param[in]  ct0   Previous transaction, or NULL to get the first
 * @retval     ct    Next transaction
 * @retval     NULL  No more transactions
 * @code
 *   controller_transaction *ct = NULL;
 *   while ((ct = controller_transaction_each(h, ct)) != NULL)
 *      ...
 * @endcode
 */
controller_transaction *
controller_transaction_each(clixon_handle           h,
                            controller_transaction *ct0)
{
    controller_transaction *ct_list = NULL;
    controller_transaction *ct;

    if (clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list) < 0 ||
        ct_list == NULL)
        return NULL;
    if (ct0 == NULL)
        return ct_list;
    ct = NEXTQ(controller_transaction *, ct0);
    return ct == ct_list ? NULL : ct;
}

/*! Find frst controller transaction with given state
 *
 * @param[in]  h     Clixon  handle
 * @param[in]  neg   If set find first that is not in this state
 * @param[in]  state Transaction state
 * @retval     ct    Transaction struct
 * @retval     NULL  Not found
 */
controller_transaction *
controller_transaction_find_bystate(clixon_handle     h,
                                    int               neg,
                                    transaction_state state)
{
    controller_transaction *ct_list = NULL;
    controller_transaction *ct = NULL;

    if (clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list) == 0 &&
        (ct = ct_list) != NULL) {
        do {
            if (neg){
                if (ct->ct_state != state)
                    break;
            }
            else if (ct->ct_state == state)
                break;
            ct = NEXTQ(controller_transaction *, ct);
        } while (ct && ct != ct_list);
    }
    return ct;
}

/*! Return number of devices in a specific transaction
 *
 * @param[in]  h      Clixon handle
 * @param[in]  tid    Transaction id
 * @param[in]  state  In state (or -1 for any)
 * @retval     nr     Number of devices in transaction
 */
int
controller_transaction_nr_devices(clixon_handle h,
                                  uint64_t      tid)
{
    device_handle dh = NULL;
    int           nr = 0;

    while ((dh = device_handle_each(h, dh)) != NULL){
        if (device_handle_tid_get(dh) == tid)
            nr++;
    }
    return nr;
}

/*! Set/update per-device result and optional reason in the transaction
 *
 * Internal helper shared by controller_transaction_device_add/skip/fail/error.
 * Records the device's outcome as a typed enum (ct_devices_result) and an
 * independent, optional reason string (ct_devices), so that no meaning is
 * encoded in string content/emptiness: every value means exactly one thing.
 * @param[in] ct     Transaction
 * @param[in] name   Device name
 * @param[in] result Per-device result (SUCCESS/FAILED/ERROR/SKIPPED)
 * @param[in] reason Reason text, or NULL if none
 * @retval    0      OK
 * @retval   -1      Error
 */
static int
controller_transaction_device_set(controller_transaction *ct,
                                  const char             *name,
                                  transaction_result      result,
                                  const char             *reason)
{
    int     retval = -1;
    cg_var *cv;

    if (ct->ct_devices_result == NULL){
        if ((ct->ct_devices_result = cvec_new(0)) == NULL){
            clixon_err(OE_UNIX, errno, "cvec_new");
            goto done;
        }
    }
    if ((cv = cvec_find(ct->ct_devices_result, name)) == NULL){
        if ((cv = cvec_add(ct->ct_devices_result, CGV_INT32)) == NULL){
            clixon_err(OE_UNIX, errno, "cvec_add");
            goto done;
        }
        if (cv_name_set(cv, name) == NULL){
            clixon_err(OE_UNIX, errno, "cv_name_set");
            goto done;
        }
    }
    cv_int32_set(cv, result);
    if (reason){
        if (ct->ct_devices == NULL){
            if ((ct->ct_devices = cvec_new(0)) == NULL){
                clixon_err(OE_UNIX, errno, "cvec_new");
                goto done;
            }
        }
        if ((cv = cvec_find(ct->ct_devices, name)) != NULL){
            if (cv_string_set(cv, reason) == NULL){
                clixon_err(OE_UNIX, errno, "cv_string_set");
                goto done;
            }
        }
        else if (cvec_add_string(ct->ct_devices, name, reason) < 0){
            clixon_err(OE_UNIX, errno, "cvec_add_string");
            goto done;
        }
    }
    retval = 0;
 done:
    return retval;
}

/*! Add device name to transaction struct, result defaults to SUCCESS
 *
 * @param[in] ct   Transaction
 * @param[in] name Device name
 * @retval    0    OK
 * @retval   -1    Error
 */
int
controller_transaction_device_add(controller_transaction *ct,
                                  const char             *name)
{
    /* Dont overwrite an existing (non-default) result if already tracked */
    if (ct->ct_devices_result && cvec_find(ct->ct_devices_result, name) != NULL)
        return 0;
    return controller_transaction_device_set(ct, name, TR_SUCCESS, NULL);
}

/*! Record a skipped device in the transaction
 *
 * @param[in] ct     Transaction
 * @param[in] name   Device name
 * @param[in] reason Reason for skipping (e.g. "disabled" or "closed")
 * @retval    0      OK
 * @retval   -1      Error
 */
int
controller_transaction_device_skip(controller_transaction *ct,
                                   const char             *name,
                                   const char             *reason)
{
    return controller_transaction_device_set(ct, name, TR_SKIPPED, reason);
}

/*! Record a failed device in the transaction for later display
 *
 * Used when a device was reverted/discarded successfully after an error, ie
 * the failure is "recoverable" and the controller's view of the device is
 * still consistent.
 * @param[in] ct     Transaction
 * @param[in] name   Device name
 * @param[in] reason Reason text, or NULL if none
 * @retval    0      OK
 * @retval   -1      Error
 */
int
controller_transaction_device_fail(controller_transaction *ct,
                                   const char             *name,
                                   const char             *reason)
{
    return controller_transaction_device_set(ct, name, TR_FAILED, reason);
}

/*! Record a device that left the transaction in an unrecoverable/inconsistent state
 *
 * Used when a device connection is force-closed mid-transaction (eg timeout,
 * invalid frame, lost connection during commit/discard), so the controller's
 * view of that device's configuration can no longer be trusted, see issue #247.
 * @param[in] ct     Transaction
 * @param[in] name   Device name
 * @param[in] reason Reason text, or NULL if none
 * @retval    0      OK
 * @retval   -1      Error
 */
int
controller_transaction_device_error(controller_transaction *ct,
                                    const char             *name,
                                    const char             *reason)
{
    return controller_transaction_device_set(ct, name, TR_ERROR, reason);
}

/*! A controller transaction (device) has failed
 *
 * This device failed, ie validation has failed, the device lost connection, etc
  * 1.1 The error is "recoverable" (eg validate fail)
  * --> 1.1.1 Trigger DISCARD of the device
  * 1.2 The error is not recoverable,
  * --> 1.2.1 close the device
  * --> 1.2.2 Leave transaction
  * --> 1.2.3 If no devices left in transaction, mark as OK
  * 1.3 Further, if the transition is not in an error state
  * --> 1.3.1 Set transition in error state
  * If >= WAIT state
  * --> 1.3.2 For all other devices in WAIT state trigger DISCARD
 * @param[in]  h      Clixon handle
 * @param[in]  func   Inline function name
 * @param[in]  line   Inline file line number
 * @param[in]  tid    Transaction id
 * @param[in]  dh     Device handler (or NULL)
 * @param[in]  devclose 0: dont close, (If dh is set)
 *                      1: dont close and leave transaction
 *                      2: close device and leave transaction
 * @param[in]  origin Originator of error
 * @param[in]  reason Reason for terminating transaction. If set && !recover -> close device
 * @retval     0      OK
 * @retval    -1      Error
 */
int
controller_transaction_failed_fn(clixon_handle           h,
                                 const char             *func,
                                 const int               line,
                                 uint64_t                tid,
                                 controller_transaction *ct,
                                 device_handle           dh,
                                 tr_failed_devclose      devclose,
                                 char                   *origin,
                                 char                   *reason)
{
    int retval = -1;

    if (ct == NULL){
        if (dh != NULL)
            device_close_connection(dh, "Device not associated with transaction");
        goto done;
    }
    clixon_debug(CLIXON_DBG_CTRL, "%s:%d tid:%" PRIu64 ", ct-state:%s, device:%s, devclose:%d, origin:%s, reason:%s",
                 func, line,
                 tid,
                 transaction_state_int2str(ct->ct_state),
                 dh?device_handle_name_get(dh):"NULL",
                 devclose,
                 origin?origin:"NULL",
                 reason?reason:"NULL");
    if (dh != NULL && devclose != TR_FAILED_DEV_IGNORE){
        if (devclose == TR_FAILED_DEV_CLOSE){
            /* 1.2 The error is not recoverable */
            /* 1.2.1 close the device */
            if (device_close_connection(dh, "%s", reason) < 0)
                goto done;
            /* Device left in an unrecoverable/inconsistent state, see issue #247 */
            if (controller_transaction_device_error(ct, device_handle_name_get(dh), reason) < 0)
                goto done;
        }
        else {
            /* Device leaves the transaction but was reverted/discarded OK */
            if (controller_transaction_device_fail(ct, device_handle_name_get(dh), reason) < 0)
                goto done;
        }
        /* 1.2.2 Leave transaction */
        device_handle_tid_set(dh, 0);
        /* 1.2.3 If no devices left in transaction, mark it as done */
        if (controller_transaction_nr_devices(h, tid) == 0){
            if (origin && ct->ct_origin == NULL){
                if ((ct->ct_origin = strdup(origin)) == NULL){
                    clixon_err(OE_UNIX, errno, "strdup");
                    goto done;
                }
            }
            if (reason && ct->ct_reason == NULL){
                if ((ct->ct_reason = strdup(reason)) == NULL){
                    clixon_err(OE_UNIX, errno, "strdup");
                    goto done;
                }
            }
            if (controller_transaction_done(h, ct, TR_FAILED) < 0)
                goto done;
        }
    }
    else if (dh != NULL && reason != NULL){
        /* The device failed recoverably but stays in the transaction */
        if (controller_transaction_device_fail(ct, device_handle_name_get(dh), reason) < 0)
            goto done;
    }
    if (ct->ct_state == TS_INIT || ct->ct_state == TS_ACTIONS){
        /* 1.3 The transition is not in an error state
           1.3.1 Set transition in error state */
        controller_transaction_state_set(ct, TS_RESOLVED, TR_FAILED);
        if (origin && ct->ct_origin == NULL) {
            if ((ct->ct_origin = strdup(origin)) == NULL){
                clixon_err(OE_UNIX, errno, "strdup");
                goto done;
            }
        }
        if (reason && ct->ct_reason == NULL) {
            if ((ct->ct_reason = strdup(reason)) == NULL){
                clixon_err(OE_UNIX, errno, "strdup");
                goto done;
            }
        }
        /* 1.3.2 For all other devices in WAIT state trigger DISCARD */
        if (controller_transaction_wait_trigger(h, tid, 0) < 0)
            goto done;
    }
    else if (ct->ct_result == TR_SUCCESS){
        clixon_err(OE_XML, 0, "Sanity: may not be in resolved OK state");
    }
    retval = 0;
 done:
    clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_DETAIL, "retval:%d", retval);
    return retval;
}

/*! Check if all devices in a transaction is in wait case
 *
 * @retval  1 All devices are in wait state
 * @retval  0 Not all devices are in wait state
 * @retval -1 Error: inconsistent states
 */
int
controller_transaction_wait(clixon_handle h,
                            uint64_t      tid)
{
    int           retval = -1;
    device_handle dh;
    int           notready = 0;
    int           wait = 0;
    int           other = 0;

    dh = NULL;
    while ((dh = device_handle_each(h, dh)) != NULL){
        if (device_handle_tid_get(dh) != tid)
            continue;
        if (
            device_handle_conn_state_get(dh) == CS_PUSH_LOCK ||
            device_handle_conn_state_get(dh) == CS_PUSH_CHECK ||
            device_handle_conn_state_get(dh) == CS_PUSH_EDIT ||
            device_handle_conn_state_get(dh) == CS_PUSH_EDIT2 ||
            device_handle_conn_state_get(dh) == CS_PUSH_VALIDATE)
            notready++;
        else if (device_handle_conn_state_get(dh) == CS_PUSH_WAIT)
            wait++;
        else
            other++;
    }
    if ((notready||wait) && other){
        clixon_err(OE_YANG, 0, "Inconsistent states: (notready||wait) && other");
        goto done;
    }
    if (wait && notready==0)
        retval = 1;
    else
        retval = 0;
 done:
    return retval;
}

/*! For all devices in WAIT state trigger commit or discard
 *
 * When discarding (commit=0), the devices in WAIT have already validated their
 * edits successfully; they are only rolled back because a peer device (or a
 * local controller-side commit/validate) failed.
 * @param[in]  h      Clixon handle
 * @param[in]  tid    Transaction id
 * @param[in]  commit 0: discard, 1: commit
 * @retval     0      OK
 * @retval    -1      Error
 */
int
controller_transaction_wait_trigger(clixon_handle h,
                                    uint64_t      tid,
                                    int           commit)
{
    int                      retval = -1;
    device_handle            dh = NULL;
    controller_transaction  *ct = NULL;
    cbuf                    *cb = NULL;

    if (!commit && (ct = controller_transaction_find(h, tid)) != NULL){
        if ((cb = cbuf_new()) == NULL){
            clixon_err(OE_UNIX, errno, "cbuf_new");
            goto done;
        }
        cprintf(cb, "Aborted: transaction failed");
        if (ct->ct_origin)
            cprintf(cb, " (%s%s%s)", ct->ct_origin, ct->ct_reason?": ":"", ct->ct_reason?ct->ct_reason:"");
    }
    while ((dh = device_handle_each(h, dh)) != NULL){
        if (device_handle_tid_get(dh) != tid)
            continue;
        if (device_handle_conn_state_get(dh) != CS_PUSH_WAIT)
            continue;
        if (commit){
            if (device_send_commit(h, dh) < 0)
                goto done;
            if (device_state_set(dh, CS_PUSH_COMMIT) < 0)
                goto done;
        }
        else{
            if (ct != NULL &&
                controller_transaction_device_fail(ct, device_handle_name_get(dh), cbuf_get(cb)) < 0)
                goto done;
            if (device_send_discard_changes(h, dh) < 0)
                goto done;
            if (device_state_set(dh, CS_PUSH_DISCARD) < 0)
                goto done;
        }
    }
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Get transactions statedata
 *
 * @param[in]    h        Clixon handle
 * @param[in]    nsc      External XML namespace context, or NULL
 * @param[in]    xpath    String with XPath syntax. or NULL for all
 * @param[out]   xstate   XML tree, <config/> on entry.
 * @retval       0        OK
 * @retval      -1        Error
 */
int
controller_transaction_statedata(clixon_handle h,
                                 cvec         *nsc,
                                 char         *xpath,
                                 cxobj        *xstate)
{
    int                     retval = -1;
    cbuf                   *cb = NULL;
    struct timeval         *tv;
    controller_transaction *ct_list = NULL;
    controller_transaction *ct = NULL;
    cg_var                 *cv;

    clixon_debug(CLIXON_DBG_CTRL|CLIXON_DBG_DETAIL, "");
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cb, "<transactions xmlns=\"%s\">", CONTROLLER_NAMESPACE);
    if (clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list) == 0 &&
        (ct = ct_list) != NULL) {
        do {
            cprintf(cb, "<transaction>");
            cprintf(cb, "<tid>%" PRIu64  "</tid>", ct->ct_id);
            if (ct->ct_state != TS_INIT)
                cprintf(cb, "<result>%s</result>", transaction_result_int2str(ct->ct_result));
            if (ct->ct_username){
                cprintf(cb, "<username>");
                xml_chardata_cbuf_append(cb, 0, ct->ct_username);
                cprintf(cb, "</username>");
            }
            if (ct->ct_reason){
                cprintf(cb, "<reason>");
                xml_chardata_cbuf_append(cb, 0, ct->ct_reason);
                cprintf(cb, "</reason>");
            }
            if (ct->ct_devices_result){
                cv = NULL;
                cprintf(cb, "<devices>");
                while ((cv = cvec_each(ct->ct_devices_result, cv)) != NULL){
                    const char *devname = cv_name_get(cv);
                    transaction_result devresult = cv_int32_get(cv);
                    const char *devreason = ct->ct_devices ? cvec_find_str(ct->ct_devices, devname) : NULL;

                    cprintf(cb, "<device><name>%s</name>", devname);
                    cprintf(cb, "<result>%s</result>", transaction_result_int2str(devresult));
                    if (devreason){
                        cprintf(cb, "<reason>");
                        if (xml_chardata_cbuf_append(cb, 0, devreason) < 0)
                            goto done;
                        cprintf(cb, "</reason>");
                    }
                    cprintf(cb, "</device>");
                }
                cprintf(cb, "</devices>");
            }
            cprintf(cb, "<state>%s</state>", transaction_state_int2str(ct->ct_state));
            if (ct->ct_description){
                cprintf(cb, "<description>");
                xml_chardata_cbuf_append(cb, 0, ct->ct_description);
                cprintf(cb, "</description>");
            }
            if (ct->ct_origin)
                cprintf(cb, "<origin>%s</origin>", ct->ct_origin);

            if (ct->ct_warning){
                cprintf(cb, "<warning>");
                xml_chardata_cbuf_append(cb, 0, ct->ct_warning);
                cprintf(cb, "</warning>");
            }
            tv = &ct->ct_timestamp0;
            if (tv->tv_sec != 0){
                char timestr[28];
                if (time2str(tv, timestr, sizeof(timestr)) < 0)
                    goto done;
                cprintf(cb, "<timestamp0>%s</timestamp0>", timestr);
            }
            tv = &ct->ct_timestamp;
            if (tv->tv_sec != 0){
                char timestr[28];
                if (time2str(tv, timestr, sizeof(timestr)) < 0)
                    goto done;
                cprintf(cb, "<timestamp>%s</timestamp>", timestr);
            }
            cprintf(cb, "</transaction>");
            ct = NEXTQ(controller_transaction *, ct);
        } while (ct && ct != ct_list);
    }
    cprintf(cb, "</transactions>");
    if (clixon_xml_parse_string(cbuf_get(cb), YB_NONE, NULL, &xstate, NULL) < 0)
        goto done;
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Transactions periodic handler,
 *
 * Save at most TRANSACTION_MAX_NR
 * Called every CONTROLLER_PERIODIC_TIMER
 * @param[in]  h   Clixon  handle
 * @retval     0   OK
 * @retval    -1   Error
 */
int
controller_transaction_periodic(clixon_handle  h)
{
    controller_transaction *ct_list = NULL;
    controller_transaction *ct = NULL;
    controller_transaction *ct1;
    struct timeval          t0;
    struct timeval          t;
    int                     i;

    gettimeofday(&t0, NULL);
    if (clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list) == 0 &&
        (ct = ct_list) != NULL) {
        ct = PREVQ(controller_transaction *, ct);
        i = 0;
        do {
            ct1 = NULL;
            timersub(&t0, &ct->ct_timestamp, &t);
            if (TRANSACTION_MAX_NR && i > TRANSACTION_MAX_NR-1){
                ct1 = ct;  /* delete later */
            }
            ct = PREVQ(controller_transaction *, ct);
            i++;
            if (ct1){
                controller_transaction_free(h, ct1);
            }
        } while (ct && ct != ct_list);
    }
    return 0;
}

/*! If transaction device rpc result data, add it to rpc reply and remove it from transaction struct
 *
 * @param[in]  h      Clixon handle
 * @param[in]  ct     Transaction
 * @param[out] cbret  Cbuf to add device rpc result data to
 * @retval     0      OK
 * @retval    -1      Error
 */
int
controller_transaction_result_get(clixon_handle           h,
                                  controller_transaction *ct,
                                  cbuf                   *cbret)
{
    int retval = -1;

    if (ct == NULL){
        clixon_err(OE_PLUGIN, EINVAL, "ct is NULL");
        goto done;
    }
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "<tid xmlns=\"%s\">%" PRIu64 "</tid>", CONTROLLER_NAMESPACE, ct->ct_id);
    if (ct->ct_devdata != NULL){
        if (clixon_xml2cbuf1(cbret, ct->ct_devdata, 0, 0, NULL, -1, 0, 0, WITHDEFAULTS_REPORT_ALL) < 0)
            goto done;
        xml_free(ct->ct_devdata);
        ct->ct_devdata = NULL;
    }
    cprintf(cbret, "</rpc-reply>");
    retval = 0;
 done:
    return retval;
}

/*! Return statistics of transactions
 *
 * @param[in]   h        Clixon handle
 * @param[in]   xml_type XML stats type
 * @param[out]  nrp      Number of transactions
 * @param[out]  szp      Size of all transactions
 * @retval      0        OK
 * @retval     -1        Error
 * @see xml_stats
 */
int
controller_transaction_stats(clixon_handle  h,
                             xml_stats_enum xml_type,
                             uint64_t      *nrp,
                             size_t        *szp)
{
    int                     retval = -1;
    controller_transaction *ct_list = NULL;
    controller_transaction *ct;
    uint64_t                nr = 0;
    size_t                  sz = 0;

    clicon_ptr_get(h, "controller-transaction-list", (void**)&ct_list);
    if ((ct = ct_list) != NULL)
        do {
            nr++;
            sz += sizeof(controller_transaction);
            if (ct->ct_username)
                sz += strlen(ct->ct_username)+1;
            if (ct->ct_sourcedb)
                sz += strlen(ct->ct_sourcedb)+1;
            if (ct->ct_description)
                sz += strlen(ct->ct_description)+1;
            if (ct->ct_origin)
                sz += strlen(ct->ct_origin)+1;
            if (ct->ct_reason)
                sz += strlen(ct->ct_reason)+1;
            if (ct->ct_warning)
                sz += strlen(ct->ct_warning)+1;
            if (ct->ct_devices)
                sz += cvec_size(ct->ct_devices)*sizeof(char *);
            if (ct->ct_devices_result)
                sz += cvec_size(ct->ct_devices_result)*sizeof(char *);
            if (ct->ct_devdata){
                if (xml_stats(ct->ct_devdata, xml_type, NULL, &sz) < 0)
                    goto done;
            }
            ct = NEXTQ(controller_transaction *, ct);
        } while (ct && ct != ct_list);
    if (nrp)
        *nrp += nr;
    if (szp)
        *szp += sz;
    retval = 0;
 done:
    return retval;
}
