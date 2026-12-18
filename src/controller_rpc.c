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
  * Backend rpc callbacks, see clixon-controller.yang for declarations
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
#include "controller_device_handle.h"
#include "controller_device_send.h"
#include "controller_transaction.h"
#include "controller_rpc.h"

/* Forward */
static int commit_push_after_actions(clixon_handle h, controller_transaction *ct, const char *candidate);
static int commit_push_fail_closed(clixon_handle h, controller_transaction *ct, device_handle closed);
static int traverse_device_group(clixon_handle h, cxobj *xdevs, cxobj **vec1, size_t vec1len, cxobj **vec2, size_t vec2len, cvec *devvec);
static int device_error(clixon_handle h, controller_transaction *ct, device_handle dh, int reason, cbuf *cbret);

/*! Find first matching xml node given an xpath prefix, a name-value literal, and a suffix
 *
 * Builds an xpath of the form "<prefix>[<key>=<value>]<suffix>" where value is safely
 * escaped/quoted using xpath_literal_encode() to avoid xpath injection via values containing
 * quote characters.
 * @param[in]  xtop    Top xml node
 * @param[in]  nsc     Namespace context
 * @param[in]  prefix  Xpath prefix, e.g. "devices/device"
 * @param[in]  key     Key/leaf name inside predicate, e.g. "name"
 * @param[in]  value   Value to match (may contain quote characters)
 * @param[in]  suffix  Xpath suffix appended after predicate, e.g. "/config" or "" (may be NULL)
 * @retval     xn      First matching node, or NULL if no match
 * @retval     NULL    Error (indistinguishable from no match, see clixon_err())
 */
static cxobj *
xpath_first_name(cxobj      *xtop,
                 cvec       *nsc,
                 const char *prefix,
                 const char *key,
                 const char *value,
                 const char *suffix)
{
    cxobj *xn = NULL;
    cbuf  *cbxp = NULL;

    if ((cbxp = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cbxp, "%s[%s=", prefix, key);
    if (xpath_literal_encode(cbxp, value, 1) < 0)
        goto done;
    cprintf(cbxp, "]%s", suffix?suffix:"");
    xn = xpath_first(xtop, nsc, "%s", cbuf_get(cbxp));
 done:
    if (cbxp)
        cbuf_free(cbxp);
    return xn;
}

/*! Connect to device via Netconf SSH
 *
 * @param[in]  h             Clixon handle
 * @param[in]  dh            Device handle, either NULL or in closed state
 * @param[in]  user          Username for ssh login
 * @param[in]  addr          Address for ssh to connect to
 * @param[in]  port          Port for ssh to connect to
 * @param[in]  stricthostkey If set ensure strict hostkey checking. Only for ssh
 * @retval     0    OK
 * @retval    -1    Error
 */
static int
connect_netconf_ssh(clixon_handle h,
                    device_handle dh,
                    const char   *user,
                    const char   *addr,
                    const char   *port,
                    int           stricthostkey)
{
    int   retval = -1;
    cbuf *cb = NULL;
    int   s;

    if (addr == NULL || dh == NULL){
        clixon_err(OE_PLUGIN, EINVAL, "xn, addr or dh is NULL");
        goto done;
    }
    if (device_handle_conn_state_get(dh) != CS_CLOSED){
        clixon_err(OE_PLUGIN, EINVAL, "dh is not closed");
        goto done;
    }
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    if (user)
        cprintf(cb, "%s@", user);
    cprintf(cb, "%s", addr);
    if (device_handle_connect(dh, CLIXON_CLIENT_SSH, cbuf_get(cb), port, stricthostkey) < 0)
        goto done;
    if (device_state_set(dh, CS_CONNECTING) < 0)
        goto done;
    s = device_handle_socket_get(dh);
    device_handle_framing_type_set(dh, NETCONF_SSH_EOM); // XXX
    cbuf_reset(cb); /* reuse cb for event dbg str */
    cprintf(cb, "Netconf ssh %s", addr);
    if (clixon_event_reg_fd(s, device_input_cb, dh, cbuf_get(cb)) < 0)
        goto done;
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Connect to device
 *
 * Typically called from commit
 * @param[in]  h      Clixon handle
 * @param[in]  xn     XML of device config
 * @param[in]  ct     Transaction
 * @param[out] reason reason, if retval is 0
 * @retval     1      OK
 * @retval     0      Connection can not be set up, see reason
 * @retval    -1      Error
 */
static int
controller_connect(clixon_handle           h,
                   cxobj                  *xn,
                   controller_transaction *ct,
                   char                  **reason)
{
    int           retval = -1;
    char         *name;
    device_handle dh;
    char         *type;
    char         *addr;
    char         *port = "22";
    char         *user = NULL;
    char         *enablestr;
    char         *yfstr;
    char         *str;
    cxobj        *xb;
    cxobj        *xdevprofile = NULL;
    cxobj        *xmod = NULL;
    cxobj        *xconfig = NULL;
    cxobj        *xyanglib = NULL;
    int           ssh_stricthostkey = 1;
    char         *domain = NULL;

    clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_DETAIL, "");
    if ((name = xml_find_body(xn, "name")) == NULL)
        goto ok;
    dh = device_handle_find(h, name); /* can be NULL */
    if ((enablestr = xml_find_body(xn, "enabled")) == NULL)
        goto ok;
    if (strcmp(enablestr, "false") == 0){
        if ((dh = device_handle_new(h, name)) == NULL)
            goto done;
        device_handle_logmsg_set(dh, strdup("Configured down"));
        goto ok;
    }
    if (dh != NULL) {
        if (device_handle_conn_state_get(dh) != CS_CLOSED)
            goto ok;
        /* Clear yangs for domain changes, upgrade etc
         * Alt: clear in device_close_connection()
         */
        device_handle_yang_lib_set(dh, NULL);
    }
    if ((xconfig = xml_find(xn, "config")) != NULL){
        if (yang_schema_yspec_rm(h, xconfig) < 0)
            goto done;
    }
    /* Find device-profile object if any */
    if ((xb = xml_find_type(xn, NULL, "device-profile", CX_ELMNT)) != NULL)
        xdevprofile = xpath_first_name(xn, NULL, "../device-profile", "name", xml_body(xb), NULL);
    if ((xb = xml_find_type(xn, NULL, "conn-type", CX_ELMNT)) == NULL)
        goto ok;
    /* If not explicit value (default value set) AND device-profile set, use that */
    if (xml_flag(xb, XML_FLAG_DEFAULT) &&
        xdevprofile)
        xb = xml_find_type(xdevprofile, NULL, "conn-type", CX_ELMNT);
    /* Only handle netconf/ssh */
    if ((type = xml_body(xb)) == NULL ||
        strcmp(type, "NETCONF_SSH")){
        if ((*reason = strdup("Connect failed: conn-type missing or not NETCONF_SSH")) == NULL)
            goto done;
        goto failed;
    }
    if ((addr = xml_find_body(xn, "addr")) == NULL){
        if ((*reason = strdup("Connect failed: addr missing")) == NULL)
            goto done;
        goto failed;
    }
    if ((xb = xml_find_type(xn, NULL, "user", CX_ELMNT)) == NULL &&
        xdevprofile){
        xb = xml_find_type(xdevprofile, NULL, "user", CX_ELMNT);
    }
    if (xb != NULL)
        user = xml_body(xb);
    if ((xb = xml_find_type(xn, NULL, "ssh-stricthostkey", CX_ELMNT)) == NULL ||
        xml_flag(xb, XML_FLAG_DEFAULT)){
        if (xdevprofile)
            xb = xml_find_type(xdevprofile, NULL, "ssh-stricthostkey", CX_ELMNT);
    }
    if (xb && (str = xml_body(xb)) != NULL)
        ssh_stricthostkey = strcmp(str, "true") == 0;
    if ((xb = xml_find_type(xn, NULL, "port", CX_ELMNT)) == NULL ||
        xml_flag(xb, XML_FLAG_DEFAULT)){
        if (xdevprofile)
            xb = xml_find_type(xdevprofile, NULL, "port", CX_ELMNT);
    }
    if (xb && (str = xml_body(xb)) != NULL)
        port = str;
    /* Now dh is either NULL or in closed state and with correct type
     * First create it if still NULL
     */
    if (dh == NULL &&
        (dh = device_handle_new(h, name)) == NULL)
        goto done;
    if ((xb = xml_find_type(xn, NULL, "yang-config", CX_ELMNT)) == NULL)
        goto ok;
    if (xml_flag(xb, XML_FLAG_DEFAULT) &&
        xdevprofile)
        xb = xml_find_type(xdevprofile, NULL, "yang-config", CX_ELMNT);
    if ((yfstr = xml_body(xb)) == NULL){
        if ((*reason = strdup("Connect failed: yang-config missing from device config")) == NULL)
            goto done;
        goto failed;
    }
    device_handle_yang_config_set(dh, yfstr); /* Cache yang config */
    if ((xb = xml_find_type(xn, NULL, "device-domain", CX_ELMNT)) == NULL ||
        xml_flag(xb, XML_FLAG_DEFAULT)){
        if (xdevprofile)
            xb = xml_find_type(xdevprofile, NULL, "device-domain", CX_ELMNT);
    }
    if (xb && (domain = xml_body(xb)) != NULL)
        if (device_handle_domain_set(dh, domain) < 0)
            goto done;
    /* Parse and save local methods into RFC 8525 yang-lib module-set/module */
    if ((xmod = xml_find_type(xn, NULL, "module-set", CX_ELMNT)) == NULL)
        xmod = xml_find_type(xdevprofile, NULL, "module-set", CX_ELMNT);
    if (xmod){
        if (xdev2yang_library(xmod, domain, &xyanglib) < 0)
            goto done;
        if (xyanglib){
            if (xml_rootchild(xyanglib, 0, &xyanglib) < 0)
                goto done;
            /* see device_recv_schema_list */
            if (device_handle_yang_lib_set(dh, xyanglib) < 0)
                goto done;
        }
    }
    if ((xb = xml_find_type(xn, NULL, "private-candidate", CX_ELMNT)) == NULL ||
        xml_flag(xb, XML_FLAG_DEFAULT)){
        if (xdevprofile)
            xb = xml_find_type(xdevprofile, NULL, "private-candidate", CX_ELMNT);
    }
    if (xb && (str = xml_body(xb)) != NULL && strcmp(str, "true") == 0)
        device_handle_flag_set(dh, DH_FLAG_PRIVATE_CANDIDATE);
    if ((xb = xml_find_type(xn, NULL, "netconf-framing", CX_ELMNT)) == NULL ||
        xml_flag(xb, XML_FLAG_DEFAULT)){
        if (xdevprofile)
            xb = xml_find_type(xdevprofile, NULL, "netconf-framing", CX_ELMNT);
    }
    if (xb && (str = xml_body(xb)) != NULL){
        if (strcmp(str, "1.0") == 0)
            device_handle_flag_set(dh, DH_FLAG_NETCONF_BASE10);
        else if (strcmp(str, "1.1") == 0)
            device_handle_flag_set(dh, DH_FLAG_NETCONF_BASE11);
    }
    if ((xb = xml_find_type(xn, NULL, "sync-rpc", CX_ELMNT)) == NULL ||
        xml_flag(xb, XML_FLAG_DEFAULT)){
        if (xdevprofile)
            xb = xml_find_type(xdevprofile, NULL, "sync-rpc", CX_ELMNT);
    }
    str = (xb != NULL) ? xml_body(xb) : NULL;
    if (device_handle_sync_rpc_set(dh, str) < 0)
        goto done;
    if ((xb = xml_find_type(xn, NULL, "yang-announce-latest", CX_ELMNT)) == NULL ||
        xml_flag(xb, XML_FLAG_DEFAULT)){
        if (xdevprofile)
            xb = xml_find_type(xdevprofile, NULL, "yang-announce-latest", CX_ELMNT);
    }
    if (xb && (str = xml_body(xb)) != NULL && strcmp(str, "false") == 0)
        device_handle_flag_reset(dh, DH_FLAG_YANG_ANNOUNCE_LATEST);
    /* Point of no return: assume errors handled in device_input_cb */
    device_handle_tid_set(dh, ct->ct_id);
    if (connect_netconf_ssh(h, dh, user, addr, port, ssh_stricthostkey) < 0) /* match */
        goto done;
 ok:
    retval = 1;
 done:
    return retval;
 failed:
    retval = 0;
    goto done;
}

/*! Iterate incoming device pattern
 *
 * @param[in]  h       Clixon handle
 * @param[in]  pattern Pattern match
 * @param[in]  xdevs   Incoming RPC XML of device-group
 * @param[in]  vec     List of configured devices
 * @param[in]  veclen  Length of vec1
 * @param[out] devvec  List of matching devices on exit
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
iterate_device(clixon_handle h,
               const char   *pattern,
               cxobj       **vec,
               size_t        veclen,
               cvec         *devvec)
{
    int     retval = -1;
    char   *devname;
    cxobj  *xn;
    cg_var *cv;
    int     i;

    for (i=0; i<veclen; i++){
        xn = vec[i];
        if ((devname = xml_find_body(xn, "name")) == NULL)
            continue;
        if (pattern != NULL && fnmatch(pattern, devname, 0) != 0)
            continue;
        if (xml_flag(xn, XML_FLAG_MARK) != 0x0)
            continue;
        if ((cv = cvec_add(devvec, CGV_VOID)) == NULL){
            clixon_err(OE_UNIX, errno, "cbuf_add");
            goto done;
        }
        cv_void_set(cv, xn);
        xml_flag_set(xn, XML_FLAG_MARK);
    }
    retval = 0;
 done:
    return retval;
}

/*! Iterate incoming device-group pattern
 *
 * @param[in]  h       Clixon handle
 * @param[in]  pattern Pattern match
 * @param[in]  vec1    List of configured devices
 * @param[in]  vec1len Length of vec1
 * @param[in]  vec2    List of configured device groups
 * @param[in]  vec2len Length of vec2
 * @param[out] devvec  List of matching devices on exit
 * @retval     0       OK
 * @retval    -1       Error
 * @note Just ignore duplicate recursive groups
 */
static int
iterate_device_group(clixon_handle h,
                     const char   *pattern,
                     cxobj       **vec1,
                     size_t        vec1len,
                     cxobj       **vec2,
                     size_t        vec2len,
                     cvec         *devvec)
{
    int    retval = -1;
    char  *devname;
    cxobj *xn;
    int    i;

    for (i=0; i<vec2len; i++){
        xn = vec2[i];
        if ((devname = xml_find_body(xn, "name")) == NULL)
            continue;
        if (pattern != NULL && fnmatch(pattern, devname, 0) != 0)
            continue;
        if (xml_flag(xn, XML_FLAG_MARK) != 0x0)
            continue;
        xml_flag_set(xn, XML_FLAG_MARK);
        if (traverse_device_group(h, xn, vec1, vec1len, vec2, vec2len, devvec) < 0)
            goto done;
    }
    retval = 0;
 done:
    return retval;
}

/*! Traverse device-group recursively
 *
 * @param[in]  h       Clixon handle
 * @param[in]  xdevs   Incoming RPC XML of device-group
 * @param[in]  vec1    List of configured devices
 * @param[in]  vec1len Length of vec1
 * @param[in]  vec2    List of configured device groups
 * @param[in]  vec2len Length of vec2
 * @param[out] devvec  List of matching devices on exit
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
traverse_device_group(clixon_handle h,
                      cxobj        *xdevs,
                      cxobj       **vec1,
                      size_t        vec1len,
                      cxobj       **vec2,
                      size_t        vec2len,
                      cvec         *devvec)
{
    int     retval = -1;
    cxobj  *xdev;
    char   *name;
    char   *pattern;
    int     ix;

    ix = 0;
    while ((xdev = xml_child_iter(xdevs, &ix, CX_ELMNT)) != NULL) {
        name = xml_name(xdev);
        if (strcmp(name, "device-name") == 0){
            if ((pattern = xml_body(xdev)) == NULL)
                continue;
            if (iterate_device(h, pattern, vec1, vec1len, devvec) < 0)
                goto done;
        }
        else if (strcmp(name, "device-group") == 0){
            if ((pattern = xml_body(xdev)) == NULL)
                continue;
            if (iterate_device_group(h, pattern, vec1, vec1len, vec2, vec2len, devvec) < 0)
            goto done;
        }
    }
    retval = 0;
 done:
    return retval;
}

static int
clearvec(clixon_handle h,
         cxobj       **vec,
         size_t        veclen)
{
    cxobj *xn;
    int    i;

    for (i=0; i<veclen; i++){
        xn = vec[i];
        xml_flag_reset(xn, XML_FLAG_MARK);
    }
    return 0;
}

/*! Compute diff, construct edit-config and send to device
 *
 * 1) get previous device synced xml
 * 2) get current and compute diff with previous
 * 3) construct an edit-config, send it and validate it
 * 4) phase 2 commit
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[in]  ct      Transaction
 * @param[in]  db      Device datastore
 * @param[out] cberr   Error message
 * @retval     1       OK
 * @retval     0       Failed, cbret set
 * @retval    -1       Error
 * @see devices_diff  for top-level all devices
 */
static int
push_device_one(clixon_handle           h,
                device_handle           dh,
                controller_transaction *ct,
                const char             *db,
                cbuf                  **cberr)
{
    int           retval = -1;
    cxobj        *x0 = NULL;
    cxobj        *x1;
    cxobj        *x1t = NULL;
    cbuf         *cb = NULL;
    char         *name;
    cxobj       **dvec = NULL;
    size_t        dlen;
    cxobj       **avec = NULL;
    size_t        alen;
    cxobj       **chvec0 = NULL;
    cxobj       **chvec1 = NULL;
    size_t        chlen;
    yang_stmt    *yspec;
    cbuf         *cbmsg1 = NULL;
    cbuf         *cbmsg2 = NULL;
    cvec         *nsc = NULL;
    struct timeval st;
    struct timeval rt;
    struct timeval t0;
    struct timeval t1;
    struct timeval tdiff;
    int            ret;

    /* Note x0 and x1 are directly modified in device_create_edit_config_diff, cannot do no-copy
       1) get previous device synced xml */
    name = device_handle_name_get(dh);
    /* If pushing from running (the default, non-actions path), running must
     * itself not be stale relative to the last successful device sync -
     * otherwise the diff below (SYNCED vs running) would silently revert
     * whatever a completed pull already learned about the device but never
     * got merged into running (github issue #253, item 2). A local edit to
     * running never touches sync-time/running-time, so this never flags a
     * legitimate "commit local, then push" workflow. */
    if (strcmp(db, "running") == 0){
        device_handle_sync_time_get(dh, &st);
        device_handle_running_time_get(dh, &rt);
        if (timercmp(&st, &rt, !=)){
            if ((*cberr = cbuf_new()) == NULL){
                clixon_err(OE_UNIX, errno, "cbuf_new");
                goto done;
            }
            cprintf(*cberr, "Device %s: running config predates the most recent successful device sync - a previous pull may not have completed correctly; pull before pushing", name);
            goto failed;
        }
    }
    if ((ret = device_config_read(h, name, "SYNCED", &x0, cberr)) < 0)
        goto done;
    if (ret == 0)
        goto failed;
    /* 2) get current and compute diff with previous */
    gettimeofday(&t0, NULL);
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cb, "devices/device[name='%s']/config", name);
    if (xmldb_get0(h, db, YB_MODULE, nsc, cbuf_get(cb), 1, WITHDEFAULTS_EXPLICIT, &x1t, NULL, NULL) < 0)
        goto done;
    if ((x1 = xpath_first(x1t, nsc, "%s", cbuf_get(cb))) == NULL){
        if ((*cberr = cbuf_new()) == NULL){
            clixon_err(OE_UNIX, errno, "cbuf_new");
            goto done;
        }
        cprintf(*cberr, "Device not configured");
        goto failed;
    }
    yspec = NULL;
    if (controller_mount_yspec_get(h, name, &yspec) < 0)
        goto done;
    if (yspec == NULL){
        if ((*cberr = cbuf_new()) == NULL){
            clixon_err(OE_UNIX, errno, "cbuf_new");
            goto done;
        }
        cprintf(*cberr, "No YANGs exists for device %s, is device connected? (set enabled=false)", name);
        goto failed;
    }
    /* What to push to device? diff between synced and actionsdb */
    if (xml_diff(x0, x1,
                 &dvec, &dlen,
                 &avec, &alen,
                 &chvec0, &chvec1, &chlen) < 0)
        goto done;
    gettimeofday(&t1, NULL);
    timersub(&t1, &t0, &tdiff);
    clixon_debug(CLIXON_DBG_CTRL, "%s: push diff (del:%zu add:%zu ch:%zu): %ld.%03lds",
                 name, dlen, alen, chlen, tdiff.tv_sec, tdiff.tv_usec/1000);
    /* 3) construct an edit-config, send it and validate it */
    if (dlen || alen || chlen){
        if (device_create_edit_config_diff(h, dh,
                                           x0, x1, yspec,
                                           dvec, dlen,
                                           avec, alen,
                                           chvec0, chvec1, chlen,
                                           &cbmsg1, &cbmsg2) < 0)
            goto done;
        if (cbmsg1)
            device_handle_outmsg_set(dh, 1, cbmsg1);
        if (cbmsg2)
            device_handle_outmsg_set(dh, 2, cbmsg2);
        if (device_send_lock(h, dh, 1) < 0)
            goto done;
        device_handle_tid_set(dh, ct->ct_id);
        if (device_state_set(dh, CS_PUSH_LOCK) < 0)
            goto done;
    }
    else{
        device_handle_tid_set(dh, 0);
    }
    retval = 1;
 done:
    if (dvec)
        free(dvec);
    if (avec)
        free(avec);
    if (chvec0)
        free(chvec0);
    if (chvec1)
        free(chvec1);
    if (cb)
        cbuf_free(cb);
    if (x0)
        xml_free(x0);
    if (x1t)
        xml_free(x1t);
    return retval;
 failed:
    retval = 0;
    goto done;
}

/*! Incoming rpc handler to sync from one or several devices
 *
 * @param[in]  h       Clixon handle
 * @param[in]  dh      Device handle
 * @param[in]  tid     Transaction id
 * @param[in]  state   0: config, 1: config+state
 * @param[in]  xpath   XPath (experimental, unclear semantics)
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error.. if retval = 0
 * @retval     1       OK
 * @retval     0       Fail, cbret set
 * @retval    -1       Error
 */
static int
pull_device_one(clixon_handle h,
                device_handle dh,
                uint64_t      tid,
                int           state,
                const char   *xpath,
                cbuf         *cbret)
{
    int  retval = -1;
    int  s;

    clixon_debug(CLIXON_DBG_CTRL, "");
    s = device_handle_socket_get(dh);
    if (device_send_get(h, dh, s, state, xpath) < 0)
        goto done;
    if (device_state_set(dh, CS_DEVICE_SYNC) < 0)
        goto done;
    device_handle_tid_set(dh, tid);
    retval = 1;
 done:
    return retval;
}

/*! Create vector of devices as a cvec from incoming device or device-group pattern
 *
 * @param[in]  h       Clixon handle
 * @param[in]  pattern Pattern match
 * @param[in]  xret    XML tree of running config, used for resolving patterns
 * @param[in]  nsc     Namespace context for xpath in xret
 * @param[in]  groups  If set, pattern is device-group, otherwise device
 * @param[out] devvecp List of matching devices on exit
 * @retval     0       OK
 * @retval    -1       Error
 * XXX cf traverse_device_group
 */
static int
devvec_create(clixon_handle h,
               const char   *pattern,
               cxobj        *xret,
               cvec         *nsc,
               int           groups,
               cvec        **devvecp)
{
    int     retval = -1;
    cxobj **vec1 = NULL;
    size_t  vec1len;
    cxobj **vec2 = NULL;
    size_t  vec2len;
    cvec    *devvec = NULL;

    if ((devvec = cvec_new(0)) == NULL){
        clixon_err(OE_UNIX, errno, "cvec_new");
        goto done;
    }
    if (xpath_vec(xret, nsc, "devices/device", &vec1, &vec1len) < 0)
        goto done;
    if (xpath_vec(xret, nsc, "devices/device-group", &vec2, &vec2len) < 0)
        goto done;
    if (groups){
        if (iterate_device_group(h, pattern, vec1, vec1len, vec2, vec2len, devvec) < 0)
            goto done;
    }
    else{
        if (iterate_device(h, pattern, vec1, vec1len, devvec) < 0)
            goto done;
    }
    *devvecp = devvec;
    devvec = NULL; /* ownership transferred */
    retval = 0;
 done:
    if (devvec)
        cvec_free(devvec);
    if (vec1){
        clearvec(h, vec1, vec1len);
        free(vec1);
    }
    if (vec2){
        clearvec(h, vec2, vec2len);
        free(vec2);
    }
    return retval;
}

/*! Check for and handle a device whose bookkeeping says OPEN but whose socket is dead
 *
 * A cheap non-blocking check for a socket the OS already knows is dead (peer sent FIN/RST,
 * or the ssh sub-process already exited), so an operation is not attempted against it only
 * to fail later via device-timeout.
 * This does not detect a silently unresponsive/black-holed peer; the SSH keepalive
 * (see clixon_client_connect_ssh) proactively closes those over time instead.
 * @param[in]  dh    Device handle
 * @param[in]  name  Device name (for logging)
 * @retval     1     Device socket was dead; connection is now closed
 * @retval     0     Device socket is alive (or could not be checked)
 * @retval    -1     Error
 */
static int
device_dead_socket_check(device_handle dh,
                          const char   *name)
{
    int sock;

    if ((sock = device_handle_socket_get(dh)) < 0)
        return 0;
    if (clixon_event_poll_hup(sock) != 1)
        return 0;
    clixon_debug(CLIXON_DBG_CTRL, "%s: %s: dead socket detected, closing", __FUNCTION__, name);
    if (device_close_connection(dh, "Socket already closed") < 0)
        return -1;
    return 1;
}

/*! Read the config of one or several remote devices
 *
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, ec client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
rpc_config_pull(clixon_handle h,
                cxobj        *xe,
                cbuf         *cbret,
                void         *arg,
                void         *regarg)
{
    int                     retval = -1;
    client_entry           *ce = (client_entry *)arg;
    char                   *pattern = NULL;
    cxobj                  *xret = NULL;
    cxobj                  *xn;
    cvec                   *nsc = NULL;
    int                     groups = 0;
    cvec                   *devvec = NULL;
    cg_var                 *cv;
    char                   *devname;
    char                   *body;
    device_handle           dh;
    controller_transaction *ct = NULL;
    char                   *str;
    cbuf                   *cberr = NULL;
    int                     transient = 0;
    int                     ret;

    clixon_debug(CLIXON_DBG_CTRL, "");
    if ((xn = xml_find(xe, "device")) != NULL)
        ;
    else if ((xn = xml_find(xe, "device-group")) != NULL)
        groups++;
    else {
        if (netconf_operation_failed(cbret, "application", "No device or device-group")< 0)
            goto done;
        goto ok;
    }
    pattern = xml_body(xn);
    if ((str = xml_find_body(xe, "transient")) != NULL)
        transient = strcmp(str, "true") == 0;
    /* A transient pull is an internal step of "show devices diff/check" */
    if ((ret = controller_transaction_new(h, ce, clicon_username_get(h),
                                           transient ? "pull transient" : "pull", 1, &ct, &cberr)) < 0)
        goto done;
    if (ret == 0){
        if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cberr))< 0)
            goto done;
        goto ok;
    }
    ct->ct_pull_transient = transient;
    if ((str = xml_find_body(xe, "merge")) != NULL)
        ct->ct_pull_merge = strcmp(str, "true") == 0;
    if ((ret = xmldb_get_cache(h, "running", &xret, NULL)) < 0)
        goto done;
    if (ret == 0){
        clixon_err(OE_DB, 0, "Error when reading from running_db, unknown error");
        goto done;
    }
    if (devvec_create(h, pattern, xret, nsc, groups, &devvec) < 0)
        goto done;
    cv = NULL;
    while ((cv = cvec_each(devvec, cv)) != NULL){
        xn = cv_void_get(cv);
        if ((devname = xml_find_body(xn, "name")) == NULL)
            continue;
        if ((body = xml_find_body(xn, "enabled")) != NULL &&
            strcmp(body, "true") != 0){
            if (controller_transaction_device_skip(ct, devname, "disabled") < 0)
                goto done;
            continue;
        }
        if ((dh = device_handle_find(h, devname)) == NULL ||
            device_handle_conn_state_get(dh) != CS_OPEN){
            if (controller_transaction_device_skip(ct, devname, "closed") < 0)
                goto done;
            continue;
        }
        if ((ret = device_dead_socket_check(dh, devname)) < 0)
            goto done;
        if (ret == 1){
            if (controller_transaction_device_skip(ct, devname, "closed") < 0)
                goto done;
            continue;
        }
        if ((ret = pull_device_one(h, dh, ct->ct_id, 0, NULL, cbret)) < 0)
            goto done;
        if (ret == 0)
            goto ok;
    }
    if (xmldb_db_reset(h, "tmpdev") < 0) /* Requires root access */
        goto done;
    if (xmldb_copy(h, "running", "tmpdev") < 0)
        goto done;
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "<tid xmlns=\"%s\">%" PRIu64"</tid>", CONTROLLER_NAMESPACE, ct->ct_id);
    cprintf(cbret, "</rpc-reply>");
    /* No device started, close transaction */
    if (controller_transaction_nr_devices(h, ct->ct_id) == 0){
        if (controller_transaction_done(h, ct, TR_SUCCESS) < 0)
            goto done;
    }
 ok:
    retval = 0;
 done:
    if (cberr)
        cbuf_free(cberr);
    if (devvec)
        cvec_free(devvec);
    return retval;
}

/*! Timeout callback of service action daemon
 *
 * @param[in] s     Socket
 * @param[in] arg   Transaction handle
 * @retval    0     OK
 * @retval   -1     Error
 */
static int
service_timeout(int   s,
                void *arg)
{
    int                     retval = -1;
    controller_transaction *ct = (controller_transaction *)arg;
    clixon_handle           h;

    clixon_debug(CLIXON_DBG_CTRL, "");
    h = ct->ct_h;
    if (ct->ct_state == TS_DONE)
        goto ok;
    if (ct->ct_state != TS_RESOLVED){ /* 1.3 The transition is not in an error state */
        clixon_log(h, LOG_NOTICE, "%s Service timeout. Waiting for transaction-actions-done rpc from service daemon for transaction %" PRIu64, __func__, ct->ct_id);
        if (controller_transaction_failed(h, ct->ct_id, ct, NULL, TR_FAILED_DEV_IGNORE, "Actions", "Timeout waiting for service daemon") < 0)
            goto done;
        if (controller_transaction_done(h, ct, TR_FAILED) < 0)
            goto done;
    }
 ok:
    retval = 0;
 done:
    return retval;
}

/*! Set timeout of service daemon
 *
 * @param[in] h   Clixon handle
 * @retval    0   OK
 * @retval   -1   Error
 */
static int
service_timeout_register(controller_transaction *ct)
{
    int            retval = -1;
    struct timeval t;
    struct timeval t1;
    int            d;

    clixon_debug(CLIXON_DBG_CTRL|CLIXON_DBG_DETAIL, "");
    gettimeofday(&t, NULL);
    if ((d = clicon_data_int_get(ct->ct_h, "controller-service-timeout")) < 0)
        t1.tv_sec = CONTROLLER_SERVICE_TIMEOUT_DEFAULT;
    else
        t1.tv_sec = d;
    t1.tv_usec = 0;
    clixon_debug(CLIXON_DBG_CTRL, "%s timeout:%ld s", ct->ct_description, t1.tv_sec);
    timeradd(&t, &t1, &t);
    if (clixon_event_reg_timeout(t, service_timeout, ct, "Controller service timeout") < 0)
        goto done;
    retval = 0;
 done:
    return retval;
}

/*! Cancel service timeout
 *
 * @param[in] h   Clixon handle
 */
static int
service_timeout_unregister(controller_transaction *ct)
{
    (void)clixon_event_unreg_timeout(service_timeout, ct);
    return 0;
}

static cxobj *
getservicekey(cxobj *xn)
{
    yang_stmt *yn;
    cvec      *cvv;
    char      *key;
    cxobj     *xkey = NULL;

    if ((yn = xml_spec(xn)) == NULL){
        clixon_err(OE_YANG, 0, "No yangspec of XML service node %s", xml_name(xn));
        goto done;
    }
    if (yang_keyword_get(yn) != Y_LIST){
        clixon_err(OE_YANG, 0, "Yangspec %s is not LIST", yang_argument_get(yn));
        goto done;
    }
    if ((cvv = yang_cvec_get(yn)) == NULL){
        clixon_err(OE_YANG, 0, "Yangspec %s does not have cvv", yang_argument_get(yn));
        goto done;
    }
    if ((key = cvec_i_str(cvv, 0)) == NULL){
        clixon_err(OE_YANG, 0, "Yangspec %s cvv does not have key", yang_argument_get(yn));
        goto done;
    }
    xkey = xml_find_type(xn, NULL, key, CX_ELMNT);
 done:
     return xkey;
}

/*! Get candidate and running, compute diff and return notification
 *
 * @param[in]  h        Clixon handle
 * @param[in]  ct       Transaction
 * @param[in]  td       Local diff transaction
 * @param[out] services 0:  No service configuration, 1: Service config
 * @param[out] cvv      Vector of changed service instances, on the form name:<service> value:<instance>
 * @retval     0        OK, cb including notify msg (or not)
 * @retval    -1        Error
 * @see devices_diff   where diff is constructed
 */
static int
controller_actions_diff(clixon_handle           h,
                        controller_transaction *ct,
                        transaction_data_t     *td,
                        int                    *services,
                        cvec                   *cvv)
{
    int     retval = -1;
    cvec   *nsc = NULL;
    cxobj  *x0s;
    cxobj  *x1s;
    cxobj  *xn;
    char   *instance;
    cxobj  *xi;
    cbuf   *cb = NULL;
    int     ix;

    x0s = xpath_first(td->td_src, nsc, "services");
    x1s = xpath_first(td->td_target, nsc, "services");
    if (x0s == NULL && x1s == NULL){
        *services = 0;
        goto ok;
    }
    *services = 1;
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    /* Check deleted */
    if (x0s){
        ix = 0;
        while ((xn = xml_child_iter(x0s, &ix, CX_ELMNT)) != NULL) {
            if (xml_flag(xn, XML_FLAG_CHANGE|XML_FLAG_DEL) == 0)
                continue;
            if ((xi = getservicekey(xn)) == NULL ||
                (instance = xml_body(xi)) == NULL)
                continue;
            /* XXX See also service_action_one where tags are also created */
            cprintf(cb, "%s[%s='%s']", xml_name(xn), xml_name(xi), instance);
            if (cvec_add_string(cvv, cbuf_get(cb), NULL) < 0){
                clixon_err(OE_UNIX, errno, "cvec_add_string");
                goto done;
            }
            cbuf_reset(cb);
        }
    }
    /* Check added */
    if (x1s){
        ix = 0;
        while ((xn = xml_child_iter(x1s, &ix, CX_ELMNT)) != NULL) {
            if (xml_flag(xn, XML_FLAG_CHANGE|XML_FLAG_ADD) == 0)
                continue;
            if ((xi = getservicekey(xn)) == NULL ||
                (instance = xml_body(xi)) == NULL)
                continue;
            /* XXX See also service_action_one where tags are also created */
            cprintf(cb, "%s[%s='%s']", xml_name(xn), xml_name(xi), instance);
            if (cvec_find(cvv, cbuf_get(cb)) == NULL &&
                cvec_add_string(cvv, cbuf_get(cb), NULL) < 0){
                clixon_err(OE_UNIX, errno, "cvec_add_string");
                goto done;
            }
            cbuf_reset(cb);
        }
    }
 ok:
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Callback function type for xml_apply
 *
 * @param[in]  x    XML node
 * @param[in]  arg  General-purpose argument
 * @retval     2    Locally abort this subtree, continue with others
 * @retval     1    Abort, dont continue with others, return 1 to end user
 * @retval     0    OK, continue
 * @retval    -1    Error, aborted at first error encounter, return -1 to end user
 */
static int
xml_add_op(cxobj *x,
           void  *arg)
{
    enum operation_type op = (intptr_t)arg;
    cxobj              *xp;
    yang_stmt          *yp;
    int                 iskey;

    if (xml_flag(x, XML_FLAG_CACHE_DIRTY) != 0x0){
        /* With inmem cache all nodes are CACHE_DIRTY: never delete list keys */
        if ((xp = xml_parent(x)) != NULL &&
            (yp = xml_spec(xp)) != NULL &&
            yang_keyword_get(yp) == Y_LIST){
            if ((iskey = yang_key_match(yp, xml_name(x), NULL)) < 0)
                return -1;
            if (iskey)
                return 0;
        }
        xml_flag_reset(x, XML_FLAG_CACHE_DIRTY);
        if (xml_add_attr(x, NETCONF_BASE_PREFIX, NETCONF_BASE_NAMESPACE, "xmlns", NULL) == NULL)
            return -1;
        if (xml_add_attr(x, "operation", xml_operation2str(op), NETCONF_BASE_PREFIX, NULL) == NULL)
            return -1;
        return 2;  /* Locally abort this subtree, continue with others, XXX trunc sub-nodes? */
    }
    return 0;
}

/*! Find the YANG schema mount-point ancestor of x, and the enclosing device element
 *
 * The mount-point XML node (the device's "config" element) always has a static YANG spec bound
 * - only its children are YANG-less/anydata in that case.
 * This walks up from x to find that mount-point node, and from
 * there its parent, which is structurally guaranteed to be the enclosing devices/device element.
 * @param[in]  x     XML node somewhere below a device's config mount-point
 * @param[out] xmntp Mount-point node ("config"), or NULL if not found
 * @param[out] xdevp Enclosing device element, or NULL if not found
 * @retval     0     OK (check xmntp and xdevp)
 */
static int
xml_find_device_mountpoint(cxobj  *x,
                           cxobj **xmntp,
                           cxobj **xdevp)
{
    cxobj     *xa;
    yang_stmt *y;

    *xmntp = NULL;
    *xdevp = NULL;
    for (xa = x; xa != NULL; xa = xml_parent(xa)){
        if ((y = xml_spec(xa)) != NULL && yang_flag_get(y, YANG_FLAG_MTPOINT) != 0){
            *xmntp = xa;
            *xdevp = xml_parent(xa);
            break;
        }
    }
    return 0;
}

/*! Index of x among the entries of its list or leaf-list (the siblings with its YANG spec)
 */
static int
list_entry_index(cxobj *x)
{
    cxobj *xs;
    int    ix = 0;
    int    i = 0;

    while ((xs = xml_child_iter(xml_parent(x), &ix, CX_ELMNT)) != NULL && xs != x)
        if (xml_spec(xs) == xml_spec(x))
            i++;
    return i;
}

/*! Record a stripped ordered-by user entry: its created path, its list and its index there
 *
 * @param[in]  ct    Transaction, the entry is added to ct_strip_positions
 * @param[in]  path  Created path of x
 * @param[in]  x     List or leaf-list entry, before it is stripped
 * @retval     0     OK
 * @retval    -1     Error
 * @see service_positions_restore
 */
static int
strip_position_add(controller_transaction *ct,
                   char                   *path,
                   cxobj                  *x)
{
    int             retval = -1;
    strip_position *sp;
    char           *parent = NULL;
    cbuf           *cb = NULL;

    if ((sp = realloc(ct->ct_strip_positions,
                      (ct->ct_strip_positions_len + 1) * sizeof(*sp))) == NULL){
        clixon_err(OE_UNIX, errno, "realloc");
        goto done;
    }
    ct->ct_strip_positions = sp;
    sp = &sp[ct->ct_strip_positions_len++];
    memset(sp, 0, sizeof(*sp));
    sp->sp_index = list_entry_index(x);
    if ((sp->sp_path = strdup(path)) == NULL){
        clixon_err(OE_UNIX, errno, "strdup");
        goto done;
    }
    if (xml2xpath(xml_parent(x), NULL, 0, 0, &parent) < 0)
        goto done;
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cb, "%s/%s", parent, xml_name(x));
    if ((sp->sp_list_xpath = strdup(cbuf_get(cb))) == NULL){
        clixon_err(OE_UNIX, errno, "strdup");
        goto done;
    }
    retval = 0;
 done:
    if (parent)
        free(parent);
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Mark device-config nodes referenced by a service's "created" path list
 *
 * For each <path> child of xc0 - a services/<name>/created node find the corresponding
 * node in xt1 and* mark it, and its ancestors, so it can later be collected by
 * xml_copy_marked() and turned into a delete edit (or destructively removed)
 * If the referenced device's YANG is not mounted, its config subtree is anydata:
 * a nested operation="delete" inside anydata is not honored by the datastore.
 * I.e., there are two paths, one for YANG-bound and one for anydata
 * @param[in]     h            Clixon handle
 * @param[in]     xc0          "created" node (from running) listing paths to device config
 * @param[in]     xt1          Target tree (eg actions/running db) to mark/purge nodes in
 * @param[in,out] replace_devs Device names (unique) needing a whole-subtree config replace
 * @param[in,out] nmarked      If non-NULL, incremented once per path marked or purged
 * @param[in,out] ct           If non-NULL, record the stripped ordered-by user entries in ct
 * @retval        0            OK
 * @retval       -1            Error
 * @see service_check_devstate
 * @see service_positions_restore
 */
static int
strip_service_mark_created_paths(clixon_handle           h,
                                 cxobj                  *xc0,
                                 cxobj                  *xt1,
                                 cvec                   *replace_devs,
                                 int                    *nmarked,
                                 controller_transaction *ct)
{
    int        retval = -1;
    cxobj     *xp;
    cxobj     *xd;
    cxobj     *xmnt;
    cxobj     *xdev;
    char      *xpath;
    char      *devname;
    yang_stmt *yspec;
    int        ret;
    int        ix;

    ix = 0;
    while ((xp = xml_child_iter(xc0, &ix, CX_ELMNT)) != NULL) {
        if (strcmp(xml_name(xp), "path") != 0)
            continue;
        if ((xpath = xml_body(xp)) == NULL)
            continue;
        if ((xd = xpath_first(xt1, NULL, "%s", xpath)) == NULL)
            continue;
        xml_find_device_mountpoint(xd, &xmnt, &xdev);
        yspec = NULL;
        if (xmnt != NULL && (ret = xml_yang_mount_get(h, xmnt, NULL, NULL, &yspec)) < 0)
            goto done;
        if (xmnt != NULL && ret == 1 && yspec != NULL){
            /* Remember where an ordered-by user entry was, so that it can be moved
             * back when the service re-creates it */
            if (ct != NULL &&
                xml_spec(xd) != NULL && yang_is_ordered_by_user(xml_spec(xd))){
                if (strip_position_add(ct, xpath, xd) < 0)
                    goto done;
            }
            /* YANG mounted: normal per-node delete-edit marking, keys resolved via YANG */
            xml_flag_set(xd, XML_FLAG_MARK|XML_FLAG_CACHE_DIRTY);
            xml_apply_ancestor(xd, (xml_applyfn_t*)xml_flag_set, (void*)XML_FLAG_CHANGE);
        }
        else{
            /* YANG not mounted: config subtree is anydata, purge now and replace */
            if (xml_purge(xd) < 0)
                goto done;
            if (xdev != NULL && (devname = xml_find_body(xdev, "name")) != NULL &&
                cvec_find(replace_devs, devname) == NULL)
                if (cvec_add_string(replace_devs, devname, NULL) < 0)
                    goto done;
        }
        if (nmarked)
            (*nmarked)++;
    }
    retval = 0;
 done:
    return retval;
}

/*! Replace a device's whole config subtree in xedit (for anydata/unmounted devices)
 *
 * Used when a device's YANG is not mounted: a nested operation="delete" inside its anydata
 * config subtree is not honored by the datastore, so instead the stale nodes are purged
 * in-memory from xt1 (see strip_service_mark_created_paths()) and the whole, already-reduced
 * subtree is sent here as a single operation="replace" edit.
 * @param[in]  xt1     Source tree (eg actions db), already purged of stale service-created nodes
 * @param[in]  xedit   Edit tree being built, appended to
 * @param[in]  devname Device whose config subtree should be replaced
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
strip_service_replace_device_config(cxobj      *xt1,
                                    cxobj      *xedit,
                                    const char *devname)
{
    int     retval = -1;
    cxobj  *xdev_src;
    cxobj  *xmnt_src;
    cxobj  *xdevices;
    cxobj  *xdev_new;
    cxobj  *xname;
    cxobj  *xconfig_new;

    if ((xdev_src = xpath_first(xt1, NULL, "devices/device[name='%s']", devname)) == NULL){
        retval = 0;
        goto done;
    }
    if ((xmnt_src = xml_find_type(xdev_src, NULL, "config", CX_ELMNT)) == NULL){
        retval = 0;
        goto done;
    }
    if ((xdevices = xml_find_type(xedit, NULL, "devices", CX_ELMNT)) == NULL)
        if ((xdevices = xml_new("devices", xedit, CX_ELMNT)) == NULL)
            goto done;
    if ((xdev_new = xml_new("device", xdevices, CX_ELMNT)) == NULL)
        goto done;
    if ((xname = xml_new("name", xdev_new, CX_ELMNT)) == NULL)
        goto done;
    if (xml_body_set(xname, devname) < 0)
        goto done;
    if ((xconfig_new = xml_new("config", xdev_new, CX_ELMNT)) == NULL)
        goto done;
    if (xml_copy(xmnt_src, xconfig_new) < 0)
        goto done;
    if (xml_add_attr(xconfig_new, NETCONF_BASE_PREFIX, NETCONF_BASE_NAMESPACE, "xmlns", NULL) == NULL)
        goto done;
    if (xml_add_attr(xconfig_new, "operation", xml_operation2str(OP_REPLACE), NETCONF_BASE_PREFIX, NULL) == NULL)
        goto done;
    retval = 0;
 done:
    return retval;
}

/*! Strip all service data in device config
 *
 * Read a datastore, for each device in the datastore, strip data created by services
 * as defined by the services vector cvv. Write back the changed datastore
 * Algorithm:
 *   1) Mark orig xd with MARK ancestors to CHANGE (also cache-dirty to overcome flag copy reset)
 *   2) Copy marked nodes to xedit tree
 *   3) Add operation="delete" to all marked nodes in xedit tree
 *   4) Unmark orig tree
 *   5) Modify tree with xmldb_put
 * If a path is created by a service but the corresponding device is closed,
 * stop and report it via closedp instead of writing anything back - the
 * caller must fail the transaction in an orderly way in that case (see
 * commit_push_fail_closed()).
 * @param[in]  h       Clixon handle
 * @param[in]  db      Database
 * @param[in]  cvv     Vector of services, if empty then all
 * @param[in]  ct      If non-NULL, record the stripped ordered-by user entries in ct,
 *                     see service_positions_restore
 * @param[out] closedp Set to device handle if a referenced device is closed
 * @retval     0       OK (check *closedp)
 * @retval    -1       Error
 * @note Differentiate between reading created from running while deleting from action-db
 */
static int
strip_service_data_from_device_config(clixon_handle           h,
                                      const char             *db,
                                      cvec                   *cvv,
                                      controller_transaction *ct)
{
    int     retval = -1;
    cxobj  *xt0 = NULL;
    cxobj  *xt1 = NULL;
    cxobj  *xc0;
    cxobj  *xc1;
    cbuf   *cbret = NULL;
    int     i;
    cxobj **vec = NULL;
    size_t  veclen;
    cg_var *cv;
    int     touch = 0;
    cxobj  *xedit = NULL;
    int     ret;
    cvec   *replace_devs = NULL;

    if ((replace_devs = cvec_new(0)) == NULL){
        clixon_err(OE_UNIX, errno, "cvec_new");
        goto done;
    }
    /* Get services/created read-only from running_db for reading */
    if (xmldb_get_cache(h, "running", &xt0, NULL) < 0)
        goto done;
    /* Get services/created and devices from action_db for deleting. */
    if ((xedit = xml_new("config", NULL, CX_ELMNT)) == NULL)
        goto done;
    if (xmldb_get_cache(h, db, &xt1, NULL) < 0)
        goto done;
    /* Go through /services/././created that match cvv service name (NULL means all)
     * then for each xpath find object and purge
     * Also remove created/name itself
     */
    if (cvec_len(cvv) != 0){ /* specific services */
        cv = NULL;
        while ((cv = cvec_each(cvv, cv)) != NULL){
            if ((xc0 = xpath_first(xt0, NULL, "services/%s/created", cv_name_get(cv))) == NULL)
                continue;
            /* Read created from read-only running */
            if (strip_service_mark_created_paths(h, xc0, xt1, replace_devs, NULL, ct) < 0)
                goto done;
            xc1 = xpath_first(xt1, NULL, "services/%s/created", cv_name_get(cv));
            if (xc1){
                /* cache-dirty just to ensure copied to new tree */
                xml_flag_set(xc1, XML_FLAG_MARK|XML_FLAG_CACHE_DIRTY);
                xml_apply_ancestor(xc1, (xml_applyfn_t*)xml_flag_set, (void*)XML_FLAG_CHANGE);
            }
            if (xml_copy_marked(xt1, xedit) < 0)
                goto done;
            if (xml_apply(xt1, CX_ELMNT, (xml_applyfn_t*)xml_flag_reset, (void*)(XML_FLAG_MARK|XML_FLAG_CHANGE|XML_FLAG_CACHE_DIRTY)) < 0)
                goto done;
            if (xml_apply(xedit, CX_ELMNT, xml_add_op, (void*)OP_DELETE) < 0)
                goto done;
            touch++;
        }
    }
    else{ /* All services */
        if (xpath_vec(xt0, NULL, "services//created", &vec, &veclen) < 0)
            goto done;
        for (i=0; i<veclen; i++){
            xc0 = vec[i];
            if (strip_service_mark_created_paths(h, xc0, xt1, replace_devs, &touch, ct) < 0)
                goto done;
        }
        if (vec)
            free(vec);
        if (xpath_vec(xt1, NULL, "services//created", &vec, &veclen) < 0)
            goto done;
        for (i=0; i<veclen; i++){
            xc1 = vec[i];
            if (xc1 && xml_purge(xc1) < 0)
                goto done;
            touch++;
        }
    }
    /* Devices whose YANG was not mounted: replace their whole (already purged) config subtree */
    cv = NULL;
    while ((cv = cvec_each(replace_devs, cv)) != NULL){
        if (strip_service_replace_device_config(xt1, xedit, cv_name_get(cv)) < 0)
            goto done;
        touch++;
    }
    if (touch){
        if ((cbret = cbuf_new()) == NULL){
            clixon_err(OE_UNIX, errno, "cbuf_new");
            goto done;
        }
        if ((ret = xmldb_put(h, db, OP_NONE, xedit, NULL, cbret)) < 0)
            goto done;
        if (ret == 0){
            clixon_err(OE_XML, 0, "xmldb_put failed");
            goto done;
        }
    }
    retval = 0;
 done:
    if (replace_devs)
        cvec_free(replace_devs);
    if (vec)
        free(vec);
    if (cbret)
        cbuf_free(cbret);
    if (xedit)
        xml_free(xedit);
    return retval;
}

/*! Check device state from service attributes
 *
 * For each <path> child of xc0 (a services/<name>/created node, normally read
 * from the read-only running datastore) find the corresponding node in xt1 and
 * mark it, and its ancestors, so it can later be collected by
 * xml_copy_marked() and turned into a delete edit.
 *
 * If a path resolves to config of a device which is closed, report it as failed and
 * end the transaction.
 * A disabled device is marked as skipped.
 * An open device is added to the transaction (defaults to SUCCESS), so it is reported
 * in eg "show transactions detail" even when the service produced no actual device
 * diff to push (eg re-applying an already-applied/unchanged service).
 * @param[in]     h       Clixon handle
 * @param[in]     ct      Transaction
 * @param[in]     xc0     "created" node (from running) listing paths to device config
 * @param[in]     xt1     Target tree (eg actions/running db) to mark nodes in
 * @retval        1       OK
 * @retval        0       Closed, caller should fail transaction
 * @retval       -1       Error
 * @see strip_service_mark_created_paths
 */
static int
service_check_devstate(clixon_handle           h,
                       controller_transaction *ct,
                       cxobj                  *xc0,
                       cxobj                  *xt1)
{
    int           retval = -1;
    cxobj        *xp;
    cxobj        *xd;
    cxobj        *xmnt;
    cxobj        *xdev;
    char         *xpath;
    char         *devname;
    char         *enabled;
    device_handle dh;
    int           error = 0;
    yang_stmt    *y;
    int           ix;

    ix = 0;
    while ((xp = xml_child_iter(xc0, &ix, CX_ELMNT)) != NULL) {
        if (strcmp(xml_name(xp), "path") != 0)
            continue;
        if ((xpath = xml_body(xp)) == NULL)
            continue;
        if ((xd = xpath_first(xt1, NULL, "%s", xpath)) == NULL)
            continue;
        /* Find enclosing config mount-point, where device is its parent */

        for (xmnt = xd; xmnt != NULL; xmnt = xml_parent(xmnt)){
            if ((y = xml_spec(xmnt)) != NULL && yang_flag_get(y, YANG_FLAG_MTPOINT) != 0)
                break;
        }
        /* if found, check if the device is closed. A disabled device is expected to be closed */
        if (xmnt != NULL && (xdev = xml_parent(xmnt)) != NULL) {
            if (strcmp(xml_name(xdev), "device") != 0)
                continue;
            if ((devname = xml_find_body(xdev, "name")) == NULL)
                continue;
            enabled = xml_find_body(xdev, "enabled");
            if (enabled != NULL && strcmp(enabled, "false") == 0){
                if (controller_transaction_device_skip(ct, devname, "disabled") < 0)
                    goto done;
                continue;
            }
            if ((dh = device_handle_find(h, devname)) != NULL &&
                device_handle_conn_state_get(dh) != CS_OPEN){
                if (error++){
                    if (controller_transaction_device_fail(ct, devname, "closed") < 0)
                        goto done;
                }
                else if (commit_push_fail_closed(h, ct, dh) < 0)
                    goto done;
            }
            else if (dh != NULL){
                /* Device open: record it as part of the transaction (defaults to SUCCESS) */
                if (controller_transaction_device_add(ct, devname) < 0)
                    goto done;
            }
        }
    }
    retval = error ? 0 : 1;
 done:
    return retval;
}

/*! Check device status referenced by "created" paths of services in cvv, post-actions
 *
 * Read-only counterpart to strip_service_data_from_device_config(), used after service action
 * scripts have completed (see commit_push_after_actions()). Action scripts run asynchronously,
 * so a device referenced by a service's "created" config may have closed (or newly appeared)
 * while actions were running; this re-checks that before the resulting device diff is pushed.
 * A disabled device is exempted, same as strip_service_data_from_device_config()/
 * strip_service_data_mark_created_paths().
 * @param[in]  h       Clixon handle
 * @param[in]  db      Database to read services/created and devices from (typically "actions")
 * @param[in]  ct      Transaction
 * @retval     1       OK
 * @retval     0       Closed
 * @retval    -1       Error
 * @see strip_service_data_from_device_config
 */
static int
commit_push_check_service_devices(clixon_handle           h,
                                  const char             *db,
                                  controller_transaction *ct)
{
    int     retval = -1;
    cxobj  *xt = NULL;
    cxobj  *xc0;
    cxobj **vec = NULL;
    size_t  veclen;
    int     i;
    cvec   *cvv;
    cg_var *cv;
    int     ret;

    cvv = ct->ct_cvv;
    if (xmldb_get_cache(h, db, &xt, NULL) < 0)
        goto done;
    if (cvec_len(cvv) != 0){ /* specific services */
        cv = NULL;
        while ((cv = cvec_each(cvv, cv)) != NULL){
            if ((xc0 = xpath_first(xt, NULL, "services/%s/created", cv_name_get(cv))) == NULL)
                continue;
            if ((ret = service_check_devstate(h, ct, xc0, xt)) < 0)
                goto done;
            if (ret == 0)
                goto closed;
        }
    }
    else{ /* All services */
        if (xpath_vec(xt, NULL, "services//created", &vec, &veclen) < 0)
            goto done;
        for (i=0; i<veclen; i++){
            xc0 = vec[i];
            if ((ret = service_check_devstate(h, ct, xc0, xt)) < 0)
                goto done;
            if (ret == 0)
                goto closed;
        }
    }
    retval = 1;
 done:
    if (vec)
        free(vec);
    return retval;
 closed:
    retval = 0;
    goto done;
}

/*! Compute diff of candidate + commit and trigger service-commit notify
 *
 * Skip non-open devices before pushing to any device.
 * Closed devices with a candidate diff are already failed by devices_diff(). Remaining
 * non-open devices have no known diff and cannot be pushed to, and their SYNCED db
 * may not exist, eg after backend restart *
 * @param[in]  h       Clixon handle
 * @param[in]  ct      Transaction
 * @param[in]  db      From where to compute diffs and push
 * @param[out] cberr   Error message (if retval = 0)
 * @retval     1       OK
 * @retval     0       Failed
 * @retval    -1       Error
 */
static int
controller_commit_push(clixon_handle           h,
                       controller_transaction *ct,
                       const char             *db,
                       cbuf                  **cberr)
{
    int           retval = -1;
    device_handle dh = NULL;
    int           ret;

    while ((dh = device_handle_each(h, dh)) != NULL){
        if (device_handle_tid_get(dh) != ct->ct_id)
            continue;
        if (device_handle_conn_state_get(dh) != CS_OPEN){
#if 0 /* Consider explicitly register as skip devices */
            if (controller_transaction_device_skip(ct, device_handle_name_get(dh), "closed") < 0)
                goto done;
#endif
            device_handle_tid_mark(dh, 0);
        }
    }
    dh = NULL;
    ct->ct_progress_hold = 1;
    while ((dh = device_handle_each(h, dh)) != NULL){
        if (device_handle_tid_get(dh) != ct->ct_id)
            continue;
        if ((ret = push_device_one(h, dh, ct, db, cberr)) < 0)
            goto done;
        if (ret == 0)  /* Failed but cbret set */
            goto failed;
    }
    ct->ct_progress_hold = 0;
    /* All push participants now added: emit one consolidated progress notification */
    if (controller_transaction_progress_notify(h, ct) < 0)
        goto done;
    retval = 1;
 done:
    ct->ct_progress_hold = 0;
    return retval;
 failed:
    retval = 0;
    goto done;
}

/*! Send NETCONF service-commit notification
 *
 * @param[in]  h     Clixon handle
 * @param[in]  ct    Transaction
 * @param[in]  cvv   Vector of services with changed configuration
 * @param[in]  diff  Diff of the services configuration
 * @retval     0     OK
 * @retval    -1     Error
 */
static int
services_commit_notify(clixon_handle           h,
                       controller_transaction *ct,
                       cvec                   *cvv,
                       int                     diff)
{
    int     retval = -1;
    cbuf   *cb = NULL;
    cg_var *cv;

    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cb, "<services-commit xmlns=\"%s\">", CONTROLLER_NAMESPACE);
    cprintf(cb, "<tid>%" PRIu64"</tid>", ct->ct_id);
    cprintf(cb, "<source>actions</source>");
    cprintf(cb, "<target>actions</target>");
    if (diff)
        cprintf(cb, "<diff>true</diff>");
    cv = NULL;
    while ((cv = cvec_each(cvv, cv)) != NULL){
        cprintf(cb, "<service>");
        xml_chardata_cbuf_append(cb, 0, cv_name_get(cv));
        cprintf(cb, "</service>");
    }
    cprintf(cb, "</services-commit>");
    if (stream_notify(h, "services-commit", "%s", cbuf_get(cb)) < 0)
        goto done;
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Compute diff of candidate, copy to actions-db and trigger service-commit notify
 *
 * Compute diff of candidate + commit, copy candidate to actions-db and
 * trigger service-commit notify
 *
 * If a service-created device config path belongs to a closed device, the
 * transaction is failed in an orderly way (see commit_push_fail_closed()) and
 * this function still returns 0.
 * @param[in]  h         Clixon handle
 * @param[in]  ct        Transaction
 * @param[in]  actions   How to trigger service-commit notifications
 * @param[in,out] tdp     Transaction data, freed and set to NULL after use since a nested
 *                       commit in commit_push_after_actions() may replace the cached trees
 * @param[in]  service_instance Optional service instance if actions=FORCE
 * @param[in]  diff      Diff of the services configuration
 * @param[in]  candidate Name of candidate-db
 * @retval     0         OK (transaction may have been failed, see above)
 * @retval    -1         Error
 */
static int
controller_commit_actions(clixon_handle           h,
                          controller_transaction *ct,
                          actions_type            actions,
                          transaction_data_t    **tdp,
                          const char             *service_instance,
			  int                     diff,
                          const char             *candidate
                          )
{
    int       retval = -1;
    cvec     *cvv = NULL;       /* Format: <service> <instance> */
    int       services = 0;
    db_elmnt *de;
    cbuf     *cbd = NULL;
    cg_var   *cv = NULL;
    char     *desc;
    int       first = 1;

    if ((cvv = cvec_new(0)) == NULL){
        clixon_err(OE_UNIX, errno, "cvec_new");
        goto done;
    }
    /* Get candidate and running, compute diff and get notification msg in return,
     * and check if there are any services at all
     * XXX may trigger if created paths are manually edited
     */
    if (controller_actions_diff(h, ct, *tdp, &services, cvv) < 0)
        goto done;
    /* td references running/candidate cache trees which a nested commit may free */
    transaction_free1(*tdp, 0);
    *tdp = NULL;
    if (actions == AT_FORCE || actions == AT_DELETE){
        cvec_reset(cvv);
        if (service_instance)
            cvec_add_string(cvv, service_instance, NULL);
    }
    /* Add triggered services to transaction description */
    if (services && cvec_len(cvv) > 0){
        if ((cbd = cbuf_new()) == NULL){
            clixon_err(OE_UNIX, errno, "cbuf_new");
            goto done;
        }
        cprintf(cbd, "%s (services: ", ct->ct_description ? ct->ct_description : "commit");
        while ((cv = cvec_each(cvv, cv)) != NULL){
            cprintf(cbd, "%s%s", first ? "" : ", ", cv_name_get(cv));
            first = 0;
        }
        cprintf(cbd, ")");
        if ((desc = strdup(cbuf_get(cbd))) == NULL){
            clixon_err(OE_UNIX, errno, "strdup");
            goto done;
        }
        if (ct->ct_description)
            free(ct->ct_description);
        ct->ct_description = desc;
    }
    /* Save service list so commit_push_after_actions() can re-check, after action scripts have
     * run, that the devices these services reference are still open (see
     * commit_push_check_service_devices()). Ownership is transferred to ct; cvv is only freed
     * below if that transfer did not happen (error before this point, or no services). */
    if (services){
        if (ct->ct_cvv)
            cvec_free(ct->ct_cvv);
        ct->ct_cvv = cvv;
    }
    /* 1) copy candidate to actions and remove all device config tagged with services */
    if ((de = xmldb_find(h, "actions")) == NULL)
        if ((de = xmldb_new(h, "actions")) == NULL)
            goto done;
    if (xmldb_copy(h, candidate, "actions") < 0)
        goto done;
    if (services && actions == AT_DELETE){
        /* Delete service, do not activate/notify actions, just push deletes to devices
           Strip service data in device config */
        if (strip_service_data_from_device_config(h, "actions", cvv, NULL) < 0)
            goto done;
        if (commit_push_after_actions(h, ct, candidate) < 0)
            goto done;
    }
    else if (services && (actions == AT_FORCE || cvec_len(cvv) > 0)){
        /* Strip service data in device config for services that changed. */
        if (strip_service_data_from_device_config(h, "actions", cvv, ct) < 0)
            goto done;
        /* IF Services exist AND
         * either service changes or forced,
         * THEN notify services
         */
        if (services_commit_notify(h, ct, cvv, diff) < 0)
            goto done;
        controller_transaction_state_set(ct, TS_ACTIONS, -1);
        if (service_timeout_register(ct) < 0)
            goto done;
    }
    else{ /* No services, proceed to next step */
        if (commit_push_after_actions(h, ct, candidate) < 0)
            goto done;
    }
    retval = 0;
 done:
    if (cvv && cvv != ct->ct_cvv)
        cvec_free(cvv);
    if (cbd)
        cbuf_free(cbd);
    return retval;
}

/*! Check if any local/meta device fields have changed in the selected device set
 *
 * These fields are ones that effect the connection to a device from clixon-controller.yang:
 * For simplicitly, these are any config leaf under the device container, EXCEPT config
 * In particular: enabled, conn-type, user, addr
 * If local diffs are made, a device push should probably not be done since a connect may be
 * necessary before the push to open/close/change device connections
 * @param[in]  h       Clixon handle
 * @param[in]  td      Transaction diff
 * @param[out] changed Device handle of changed device, if any
 * @retval     0       OK
 * @retval    -1       Error
 * @see devices_diff   where diff is constructed
 */
static int
devices_local_change(clixon_handle       h,
                     transaction_data_t *td,
                     device_handle      *changed)
{
    int    retval = -1;
    cxobj *x0d;
    cxobj *x1d;
    cxobj *xd = NULL;
    cxobj *xi;
    cvec  *nsc = NULL;
    char  *name;
    int    ix;
    int    ixc;

    x0d = xpath_first(td->td_src, nsc, "devices");
    x1d = xpath_first(td->td_target, nsc, "devices");
    if (x0d && td->td_dlen){     /* Check deleted */
        ix = 0;
        while ((xd = xml_child_iter(x0d, &ix, CX_ELMNT)) != NULL) {
            if (strcmp(xml_name(xd), "device") != 0)
                continue;
            ixc = 0;
            while ((xi = xml_child_iter(xd, &ixc, CX_ELMNT)) != NULL) {
                if (strcmp(xml_name(xi), "config") != 0 &&
                    xml_flag(xi, XML_FLAG_DEL) != 0){
                    break;
                }
            }
            if (xi != NULL)
                break;
        }
    }
    if (xd==NULL && x1d && (td->td_alen || td->td_clen)){ /* Check added or changed */
        ix = 0;
        while ((xd = xml_child_iter(x1d, &ix, CX_ELMNT)) != NULL) {
            if (strcmp(xml_name(xd), "device") != 0)
                continue;
            ixc = 0;
            while ((xi = xml_child_iter(xd, &ixc, CX_ELMNT)) != NULL) {
                if (strcmp(xml_name(xi), "config") != 0 &&
                    xml_flag(xi, XML_FLAG_CHANGE|XML_FLAG_ADD) != 0){
                    break;
                }
            }
            if (xi != NULL)
                break;
        }
    }
    if (xd){
        name = xml_find_body(xd, "name");
        if ((*changed = device_handle_find(h, name)) == NULL){
            clixon_err(OE_XML, 0, "device %s not found in transaction", name);
            goto done;
        }
    }
    retval = 0;
 done:
    return retval;
}

/*! Check whether a device's config subtree differs between candidate and running.
 *
 * Reuses the already-loaded td->td_src / td->td_target trees from devices_diff().
 * The <device> node may carry XML_FLAG_SKIP; the <config> child does not.
 * @param[in]  td       Diff transaction (td_src=running, td_target=candidate)
 * @param[in]  devname  Device name
 * @param[out] changep  Set to 1 if config differs, 0 if same
 * @retval     0        OK
 * @retval    -1        Error
 */
static int
device_config_diff(transaction_data_t *td,
                   const char         *devname,
                   int                *changep)
{
    int     retval = -1;
    cxobj  *xdev_run;
    cxobj  *xdev_cand;
    cxobj **dvec   = NULL;
    cxobj **avec   = NULL;
    cxobj **chvec0 = NULL;
    cxobj **chvec1 = NULL;
    size_t  dlen;
    size_t  alen;
    size_t  chlen;

    *changep = 0;
    xdev_run  = xpath_first_name(td->td_src,    NULL, "devices/device", "name", devname, "/config");
    xdev_cand = xpath_first_name(td->td_target, NULL, "devices/device", "name", devname, "/config");
    if (xdev_run == NULL && xdev_cand == NULL)
        ; /* no config on either side: no change */
    else if (xdev_run == NULL || xdev_cand == NULL)
        *changep = 1;
    else {
        if (xml_diff(xdev_run, xdev_cand,
                     &dvec, &dlen, &avec, &alen,
                     &chvec0, &chvec1, &chlen) < 0)
            goto done;
        *changep = (dlen || alen || chlen) ? 1 : 0;
    }
    retval = 0;
  done:
    if (dvec)   free(dvec);
    if (avec)   free(avec);
    if (chvec0) free(chvec0);
    if (chvec1) free(chvec1);
    return retval;
}

/*! Diff candidate/running and fill in a diff transaction structure for devices in transaction
 *
 * and check if any changed device is closed
 * @param[in]  h         Clixon handle
 * @param[in]  ct        Controller transaction
 * @param[in]  candidate Name of candidate-db
 * @param[out] td        Diff structure
 * @param[out] closed    (First) Changed device handle which is also closed
 * @retval     0         OK
 * @retval    -1         Error
 */
static int
devices_diff(clixon_handle           h,
             controller_transaction *ct,
             const char             *candidate,
             transaction_data_t     *td,
             device_handle          *closed)
{
    int           retval = -1;
    cvec         *nsc = NULL;
    cxobj        *xn;
    device_handle dh;
    char         *name;
    int           i;
    int           touch;
    int           dead;
    struct timeval t0;
    struct timeval t1;
    struct timeval tdiff;

    *closed = NULL;
    if (candidate == NULL){
        clixon_err(OE_DB, EINVAL, "candidate is NULL");
        goto done;
    }
    if (xmldb_get_cache(h, candidate, &td->td_target, NULL) < 0)
        goto done;
    if (xmldb_get_cache(h, "running", &td->td_src, NULL) < 0)
        goto done;
    /* Remove devices not in transaction */
    dh = NULL;
    while ((dh = device_handle_each(h, dh)) != NULL){
        if (device_handle_tid_get(dh) == ct->ct_id)
            continue;
        name = device_handle_name_get(dh);
        if ((xn = xpath_first_name(td->td_src, nsc, "devices/device", "name", name, NULL)) != NULL)
            xml_flag_set(xn, XML_FLAG_SKIP);
        if ((xn = xpath_first_name(td->td_target, nsc, "devices/device", "name", name, NULL)) != NULL)
            xml_flag_set(xn, XML_FLAG_SKIP);
    }
    gettimeofday(&t0, NULL);
    if (xml_diff(td->td_src,
                 td->td_target,
                &td->td_dvec,      /* removed: only in running */
                &td->td_dlen,
                &td->td_avec,      /* added: only in candidate */
                &td->td_alen,
                &td->td_scvec,     /* changed: original values */
                &td->td_tcvec,     /* changed: wanted values */
                &td->td_clen) < 0)
        goto done;
    gettimeofday(&t1, NULL);
    timersub(&t1, &t0, &tdiff);
    clixon_debug(CLIXON_DBG_CTRL, "transaction %" PRIu64 ": devices diff (del:%zu add:%zu ch:%zu): %ld.%03lds",
                 ct->ct_id, td->td_dlen, td->td_alen, td->td_clen, tdiff.tv_sec, tdiff.tv_usec/1000);
    /* Mark flags, see also validate_common */
    for (i=0; i<td->td_dlen; i++){ /* Also down */
        xn = td->td_dvec[i];
        xml_flag_set(xn, XML_FLAG_DEL);
        xml_apply(xn, CX_ELMNT, (xml_applyfn_t*)xml_flag_set, (void*)XML_FLAG_DEL);
        xml_apply_ancestor(xn, (xml_applyfn_t*)xml_flag_set, (void*)XML_FLAG_CHANGE);
    }
    for (i=0; i<td->td_alen; i++){ /* Also down */
        xn = td->td_avec[i];
        xml_flag_set(xn, XML_FLAG_ADD|XML_FLAG_DEL);
        xml_apply(xn, CX_ELMNT, (xml_applyfn_t*)xml_flag_set, (void*)XML_FLAG_ADD);
        xml_apply_ancestor(xn, (xml_applyfn_t*)xml_flag_set, (void*)XML_FLAG_CHANGE);
    }
    for (i=0; i<td->td_clen; i++){ /* Also up */
        xn = td->td_scvec[i];
        xml_flag_set(xn, XML_FLAG_CHANGE);
        xml_apply_ancestor(xn, (xml_applyfn_t*)xml_flag_set, (void*)XML_FLAG_CHANGE);
        xn = td->td_tcvec[i];
        xml_flag_set(xn, XML_FLAG_CHANGE);
        xml_apply_ancestor(xn, (xml_applyfn_t*)xml_flag_set, (void*)XML_FLAG_CHANGE);
    }
    /* Check if any device with changes is closed */
    dh = NULL;
    while ((dh = device_handle_each(h, dh)) != NULL){
        touch = 0;
        if (device_handle_tid_get(dh) != ct->ct_id)
            continue;
        name = device_handle_name_get(dh);
        if ((xn = xpath_first_name(td->td_src, nsc, "devices/device", "name", name, NULL)) != NULL){
            if (xml_flag(xn, XML_FLAG_CHANGE) != 0)
                touch++;
        }
        if ((xn = xpath_first_name(td->td_target, nsc, "devices/device", "name", name, NULL)) != NULL){
            if (xml_flag(xn, XML_FLAG_CHANGE) != 0)
                touch++;
        }
        if (touch){
            if (device_handle_conn_state_get(dh) != CS_OPEN){
                *closed = dh;
                break;
            }
            if ((dead = device_dead_socket_check(dh, name)) < 0)
                goto done;
            if (dead == 1){
                *closed = dh;
                break;
            }
        }
    }
    retval = 0;
 done:
    return retval;
}

/*! Add devices with XML changes in td diff to a transaction
 *
 * Iterates all OPEN devices with TID == ct->ct_id. Checks XML_FLAG_CHANGE in
 * both the source and target sides of the diff. Calls
 * controller_transaction_device_add() for each touched device.
 *
 * Callers are expected to have already screened td for closed devices with a
 * diff via devices_diff()'s closed output param and failed the transaction
 * before reaching here (see commit_push_fail_closed()) - a closed device with
 * a diff must never be silently included in a push. The check below is a
 * defensive internal-error backstop in case that precondition is ever broken
 * by a future caller, not the primary detection path.
 * @param[in]  h   Clixon handle
 * @param[in]  ct  Transaction
 * @param[in]  td  Pre-computed diff (from devices_diff)
 * @retval     0   OK
 * @retval    -1   Error
 */
static int
populate_devices_from_diff(clixon_handle           h,
                           controller_transaction *ct,
                           transaction_data_t     *td)
{
    int           retval = -1;
    device_handle dh;
    char         *devname;
    cxobj        *xn;
    int           touch;

    dh = NULL;
    while ((dh = device_handle_each(h, dh)) != NULL){
        if (device_handle_tid_get(dh) != ct->ct_id)
            continue;
        devname = device_handle_name_get(dh);
        touch = 0;
        if ((xn = xpath_first_name(td->td_src, NULL, "devices/device", "name", devname, NULL)) != NULL)
            if (xml_flag(xn, XML_FLAG_CHANGE) != 0)
                touch++;
        if ((xn = xpath_first_name(td->td_target, NULL, "devices/device", "name", devname, NULL)) != NULL)
            if (xml_flag(xn, XML_FLAG_CHANGE) != 0)
                touch++;
        if (device_handle_conn_state_get(dh) != CS_OPEN){
            if (touch){
                /* Should have been caught earlier by devices_diff()'s closed
                 * detection; a closed device with a diff must never be
                 * silently dropped here. */
                clixon_err(OE_PLUGIN, 0,
                          "Closed device %s has a diff but was not failed before populate_devices_from_diff",
                          devname);
                goto done;
            }
            continue;
        }
        if (touch){
            if (controller_transaction_device_add(ct, devname) < 0)
                goto done;
        }
    }
    retval = 0;
  done:
    return retval;
}

/*! Fail a transaction because a device with a service-generated diff is closed
 *
 * Used post-actions (both diff and push modes) since a closed device cannot be
 * diffed/pushed against live config, and the pre-populate closed-check in
 * rpc_controller_commit() runs before services modify the actions db, so it
 * cannot catch diffs that only materialize after service actions have run.
 * @param[in]  h      Clixon handle
 * @param[in]  ct     Transaction
 * @param[in]  closed Device handle of the closed device
 * @retval     0      OK
 * @retval    -1      Error
 */
static int
commit_push_fail_closed(clixon_handle           h,
                        controller_transaction *ct,
                        device_handle           closed)
{
    int   retval = -1;
    char *devname;

    devname = device_handle_name_get(closed);
    if (controller_transaction_device_fail(ct, devname, "closed") < 0)
        goto done;
    if ((ct->ct_origin = strdup(devname)) == NULL){
        clixon_err(OE_UNIX, errno, "strdup");
        goto done;
    }
    if ((ct->ct_reason = strdup("Device is closed")) == NULL){
        clixon_err(OE_UNIX, errno, "strdup");
        goto done;
    }
    if (controller_transaction_done(h, ct, TR_FAILED) < 0)
        goto done;
    retval = 0;
 done:
    return retval;
}

/*! Compare two stripped entries: by list, then by index in the list
 */
static int
strip_position_cmp(const void *a,
                   const void *b)
{
    const strip_position *pa = a;
    const strip_position *pb = b;
    int                   cmp;

    if ((cmp = strcmp(pa->sp_list_xpath, pb->sp_list_xpath)) != 0)
        return cmp;
    return pa->sp_index - pb->sp_index;
}

/*! Move x to index i among the entries of its list, or last if the list has fewer entries
 *
 * @param[in]  x  List or leaf-list entry
 * @param[in]  i  Index among the other entries of its list
 * @retval     0  OK
 * @retval    -1  Error
 */
static int
list_entry_move(cxobj *x,
                int    i)
{
    cxobj     *xp = xml_parent(x);
    yang_stmt *y = xml_spec(x);
    cxobj     *xs;
    int        slot;
    int        ix = 0;
    int        k = 0;

    if (list_entry_index(x) == i)
        return 0;
    slot = xml_child_order(xp, x); /* Where it was, if it is the only entry */
    if (xml_rm(x) < 0)
        return -1;
    /* The slot of the entry now at index i, or the slot after the last entry */
    while ((xs = xml_child_iter(xp, &ix, CX_ELMNT)) != NULL){
        if (xml_spec(xs) != y)
            continue;
        if (k++ == i){
            slot = ix - 1;
            break;
        }
        slot = ix;
    }
    if (xml_child_insert_pos(xp, x, slot) < 0)
        return -1;
    xml_parent_set(x, xp);
    xml_flag_set(x, XML_FLAG_CACHE_DIRTY);
    xml_apply_ancestor(x, (xml_applyfn_t*)xml_flag_set, (void*)XML_FLAG_CACHE_DIRTY);
    return 0;
}

/*! Move ordered-by user entries that the services re-created back where they were
 *
 * strip_service_data_from_device_config() deletes the services' entries from the actions db,
 * and the services write them back. A new ordered-by user entry is appended last, so an
 * unchanged entry would move to the end of its list, and the device would be pushed.
 *
 * The entries of each list are moved back in their order before the strip. An entry that the
 * services did not re-create is skipped, and the stripped entries after it in its list move up
 * one, so that every entry stays between the same neighbours. Example, s1 and s2 are stripped:
 *   Before the strip:          A s1 B s2 C
 *   Services re-create both:   A B C s1 s2   s1 to index 1, then s2 to index 3: A s1 B s2 C
 *   Services re-create s2:     A B C s2      s2 to index 3-1: A B s2 C
 * @param[in]  h   Clixon handle
 * @param[in]  ct  Transaction, with the entries in ct_strip_positions
 * @retval     0   OK
 * @retval    -1   Error
 */
static int
service_positions_restore(clixon_handle           h,
                          controller_transaction *ct)
{
    int             retval = -1;
    cxobj          *xt = NULL;
    cxobj          *xd;
    strip_position *sp;
    char           *list = NULL;
    int             dropped = 0; /* Stripped entries before sp in its list that are gone */
    int             i;

    if (ct->ct_strip_positions_len == 0)
        goto ok;
    if (xmldb_get_cache(h, "actions", &xt, NULL) < 0)
        goto done;
    /* Lowest index first within each list, so the entries before each move are already in place */
    qsort(ct->ct_strip_positions, ct->ct_strip_positions_len, sizeof(strip_position),
          strip_position_cmp);
    for (i=0; i<ct->ct_strip_positions_len; i++){
        sp = &ct->ct_strip_positions[i];
        if (list == NULL || strcmp(list, sp->sp_list_xpath) != 0){
            list = sp->sp_list_xpath;
            dropped = 0;
        }
        if ((xd = xpath_first(xt, NULL, "%s", sp->sp_path)) == NULL){
            dropped++;
            continue;
        }
        if (list_entry_move(xd, sp->sp_index - dropped) < 0)
            goto done;
    }
 ok:
    retval = 0;
 done:
    return retval;
}

/*! Push commit after actions completed, potentially start device push process
 *
 * Devices are removed of no device diff
 *
 * If service actions ran (ct_actions_type != AT_NONE), the changed services and the devices
 * their "created" config references are recomputed and re-checked for closed status, mirroring
 * the pre-actions check in controller_commit_actions()/strip_service_data_from_device_config():
 * action scripts run asynchronously, so a device can close (or a service reference can appear)
 * while they were running, after the pre-actions check has already passed.
 * @param[in]  h    Clixon handle
 * @param[in]  ct   Transaction
 * @param[in]  candidate Name of candidate-db
 * @retval     0    OK
 * @retval    -1    Error
 * @see commit_push_check_service_devices
 */
static int
commit_push_after_actions(clixon_handle           h,
                          controller_transaction *ct,
                          const char             *candidate)
{
    int                 retval = -1;
    cbuf               *cberr = NULL;
    int                 ret;
    transaction_data_t *td = NULL;
    device_handle       closed = NULL;

    /* Dump volatile actions db to disk */
    if (ct->ct_actions_type != AT_NONE && strcmp(ct->ct_sourcedb, "actions") == 0) {
        if (xmldb_populate(h, "actions") < 0)
            goto done;
        if (xmldb_write_cache2file(h, "actions") < 0)
            goto done;
        // XXX validate actions?
    }
    if (ct->ct_push_type == PT_NONE){
        /* For diff mode with service actions: compute diff of actions vs running
         * to populate ct_devices.  The pre-populate block in rpc_controller_commit()
         * runs before services modify the actions db, so no device changes are found
         * there and no devices are added.
         */
        if (ct->ct_actions_type != AT_NONE){
            /* This only catches changes to device config diffs, which is necessary for population and push
             * However, it does not catch what the services actually has written to the actions db
             * But catches what is deleted
             */
            if ((td = transaction_new()) == NULL)
                goto done;
            if (devices_diff(h, ct, "actions", td, &closed) < 0)
                goto done;
            if (closed != NULL){
                if (commit_push_fail_closed(h, ct, closed) < 0)
                    goto done;
                goto ok;
            }
            /* Re-check devices referenced by services that changed while actions ran:
             * see comment on commit_push_check_service_devices() below */
            if (cvec_len(ct->ct_cvv) > 0){
                if ((ret = commit_push_check_service_devices(h, "actions", ct)) < 0)
                    goto done;
                if (ret == 0)
                    goto ok;
            }
            if (populate_devices_from_diff(h, ct, td) < 0)
                goto done;
        }
        if (controller_transaction_done(h, ct, TR_SUCCESS) < 0)
            goto done;
    }
    else{
        /* For validate and commit on actual devices
         * Compute diff of candidate + commit and trigger service
         * If some device diff is zero, then remove device from transaction
         * Closed devices are only caught by the pre-populate diff in rpc_controller_commit()
         * if the diff was already present in candidate before actions ran (eg local edits).
         * Service-generated diffs (eg 'apply') only appear here, in the actions-db, after
         * actions have run - so re-check for closed devices with a diff before pushing. */
        if ((td = transaction_new()) == NULL)
            goto done;
        if (devices_diff(h, ct, "actions", td, &closed) < 0)
            goto done;
        if (closed != NULL){
            if (commit_push_fail_closed(h, ct, closed) < 0)
                goto done;
            goto ok;
        }
        if (cvec_len(ct->ct_cvv) > 0){
            /* Re-check devices referenced by services that changed while actions ran:
             * see comment on commit_push_check_service_devices() below */
            if ((ret = commit_push_check_service_devices(h, "actions", ct)) < 0)
                goto done;
            if (ret == 0)
                goto ok;
        }
        if ((ret = controller_commit_push(h, ct, "actions", &cberr)) < 0)
            goto done;
        if (ret == 0){
            if ((ct->ct_origin = strdup("controller")) == NULL){
                clixon_err(OE_UNIX, errno, "strdup");
                goto done;
            }
            if ((ct->ct_reason = strdup(cbuf_get(cberr))) == NULL){
                clixon_err(OE_UNIX, errno, "strdup");
                goto done;
            }
            if (controller_transaction_done(h, ct, TR_FAILED) < 0)
                goto done;
        }
        /* No device started, close transaction */
        else if (controller_transaction_nr_devices(h, ct->ct_id) == 0){
            if (ct->ct_actions_type != AT_NONE && strcmp(ct->ct_sourcedb, "candidate")==0){
                if ((cberr = cbuf_new()) == NULL){
                    clixon_err(OE_UNIX, errno, "cbuf_new");
                    goto done;
                }
                /* What to copy to candidate and commit to running? */
                if (xmldb_copy(h, "actions", candidate) < 0)
                    goto done;
                /* XXX: recursive creates transaction */
                if ((ret = candidate_commit(h, NULL, candidate, 0, 0, cberr)) < 0){
                    /* Handle that candidate_commit can return < 0 if transaction ongoing */
                    cprintf(cberr, "%s", clixon_err_reason()); // XXX encode
                    ret = 0;
                }
                if (ret == 1){
                    if (xmldb_post_commit(h, ct->ct_client_id) < 0)
                        goto done;
                }
                if (clicon_option_bool(h, "CLICON_AUTOLOCK"))
                    xmldb_unlock(h, candidate);
                if (ret == 0){ // XXX awkward, cb ->xml->cb
                    cxobj *xerr = NULL;
                    cbuf *cberr2 = NULL;
                    if ((cberr2 = cbuf_new()) == NULL){
                        clixon_err(OE_UNIX, errno, "cbuf_new");
                        goto done;
                    }
                    if (clixon_xml_parse_string(cbuf_get(cberr), YB_NONE, NULL, &xerr, NULL) < 0)
                        goto done;
                    if (netconf_err2cb(h, xerr, cberr2) < 0)
                        goto done;
                    if (controller_transaction_failed(h, ct->ct_id, ct, NULL, TR_FAILED_DEV_LEAVE,
                                                      NULL,
                                                      cbuf_get(cberr2)) < 0)
                        goto done;
                    if (xerr)
                        xml_free(xerr);
                    if (cberr2)
                        cbuf_free(cberr2);
                    goto ok;
                }
            }
            if ((ct->ct_reason = strdup("No device configuration changed, no push necessary")) == NULL){
                clixon_err(OE_UNIX, errno, "strdup");
                goto done;
            }
            if (controller_transaction_done(h, ct, TR_SUCCESS) < 0)
                goto done;
        }
        else{
            /* Some or all started */
        }
    }
 ok:
    retval = 0;
 done:
    if (td)
        transaction_free1(td, 0);
    if (cberr)
        cbuf_free(cberr);
    return retval;
}

/*! Helpful error message if a device is closed or changed
 *
 * @param[in]  h      Clixon handle
 * @param[in]  ct     Controller transaction
 * @param[in]  dh     Device handle (reason=0,1)
 * @param[in]  reason 0: closed, 1: changed, 2: no devices, 3: no changes
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @retval     0      OK
 * @retval    -1      Error
 */
static int
device_error(clixon_handle           h,
             controller_transaction *ct,
             device_handle           dh,
             int                     reason,
             cbuf                   *cbret)
{
    int   retval = -1;
    cbuf *cb = NULL;
    char *name = NULL;

    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    if (dh)
        name = device_handle_name_get(dh);
    switch (reason){
    case 0: /* closed */
        cprintf(cb, "Device is closed: '%s'", name);
        break;
    case 1: /* changed */
        cprintf(cb, "Device '%s': local fields are changed (try 'commit local' instead)", name);
        break;
    case 2: /* empty */
        cprintf(cb, "No devices are selected (or no devices exist) and you have requested commit PUSH");
        break;
    case 3: /* unchanged */
        cprintf(cb, "No change to devices");
        break;
    }
    if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cb))< 0)
        goto done;
    if (controller_transaction_done(h, ct, TR_FAILED) < 0)
        goto done;
    if (name && (ct->ct_origin = strdup(name)) == NULL){
        clixon_err(OE_UNIX, errno, "strdup");
        goto done;
    }
    if ((ct->ct_reason = strdup(cbuf_get(cb))) == NULL){
        clixon_err(OE_UNIX, errno, "strdup");
        goto done;
    }
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Extended commit: trigger actions and device push
 *
 * Differs from commit local (regular NETCONF commit) in that it can trigger service actions and device push,
 * and that it can be used without candidate (in which case the source is running)
 * To find comparison with regular commit, see candidate_commit in:
 * - device_state_handler for PUSH-VALIDATE
 * - commit_push_after_action  (if no devices)
 * The handling of the device state is dependent on if they are touched by the transaction or not, meaning
 * there is a manual edit in that device config or if a service edits that config.
 *
 * Disabled devices are skipped
 * Closed devices: if they are edited locally or by a service, the transaction fails as follows:
 * 1. Local edits are checked initially in rpc_controller_commit() before any service actions are run
 * 2. controller_commit_actions()/strip_service_data_from_device_config():
 *    Service-generated edits: list of objects that have been changed by the service actions
 * 3. commit_push_after_actions(): Service-generated edits after service actions have run
 *
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, ec client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 * TODO: device-groups
 */
static int
rpc_controller_commit(clixon_handle h,
                      cxobj        *xe,
                      cbuf         *cbret,
                      void         *arg,
                      void         *regarg)
{
    client_entry           *ce = (client_entry *)arg;
    int                     retval = -1;
    controller_transaction *ct = NULL;
    char                   *str;
    char                   *pattern = NULL;
    int                     groups = 0;
    cvec                   *devvec = NULL;
    cg_var                 *cv;
    cxobj                  *xret = NULL;
    cxobj                  *xn = NULL;
    cvec                   *nsc = NULL;
    char                   *devname;
    char                   *sourcedb = NULL;
    actions_type            actions = AT_NONE;
    push_type               pusht = PT_NONE;
    cbuf                   *cbtr = NULL;
    cbuf                   *cberr = NULL;
    device_handle           closed = NULL;
    device_handle           changed = NULL;
    transaction_data_t     *td = NULL;
    cvec                   *disabled_devs = NULL;
    char                   *service_instance = NULL;
    int                     diff = 0;
    char                   *candidate = NULL;
    char                   *body;
    device_handle           dh;
    int                     changed_flag;
    int                     ret;
    struct timeval          t0;
    struct timeval          t1;
    struct timeval          tdiff;

    clixon_debug(CLIXON_DBG_CTRL, "");
    if ((xn = xml_find(xe, "device")) != NULL)
        ;
    else if ((xn = xml_find(xe, "device-group")) != NULL)
        groups++;
    if (xn)
        pattern = xml_body(xn);
    else
        pattern = "*";
    if ((str = xml_find_body(xe, "source")) == NULL){ /* on the form ds:running */
        if (netconf_operation_failed(cbret, "application", "sourcedb not supported")< 0)
            goto done;
        goto ok;
    }
    /* strip prefix, eg ds: */
    if (nodeid_split(str, NULL, &sourcedb) < 0)
        goto done;
    if (sourcedb == NULL ||
        (strcmp(sourcedb, "candidate") != 0 && strcmp(sourcedb, "running") != 0)){
        if (netconf_operation_failed(cbret, "application", "sourcedb not supported")< 0)
            goto done;
        goto ok;
    }
    if (xmldb_find_create(h, "candidate", ce->ce_id, NULL, &candidate) < 0)
        goto done;
    if (candidate == NULL){
        clixon_err(OE_DB, 0, "No candidate struct");
        goto done;
    }
    /* Local validate if candidate */
    if (strcmp(sourcedb, "candidate") == 0){
        gettimeofday(&t0, NULL);
        if ((ret = candidate_validate(h, candidate, cbret)) < 0)
            goto done;
        gettimeofday(&t1, NULL);
        timersub(&t1, &t0, &tdiff);
        clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_TIMING, "controller-commit: local validate: %ld.%03lds",
                     tdiff.tv_sec, tdiff.tv_usec/1000);
        if (ret == 0)
            goto ok;
    }
    if ((cbtr = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    if ((str = xml_find_body(xe, "actions")) != NULL)
        actions = actions_type_str2int(str);
    if ((str = xml_find_body(xe, "push")) != NULL)
        pusht = push_type_str2int(str);
    service_instance = xml_find_body(xe, "service-instance");
    if (actions == AT_NONE && pusht == PT_VALIDATE)
        cprintf(cbtr, "validate");
    else if (actions == AT_NONE && pusht == PT_COMMIT)
        cprintf(cbtr, "commit");
    else if (actions == AT_CHANGE && pusht == PT_NONE)
        cprintf(cbtr, "commit diff");
    else if (actions == AT_CHANGE && pusht == PT_VALIDATE)
        cprintf(cbtr, "validate");
    else if (actions == AT_CHANGE && pusht == PT_COMMIT)
        cprintf(cbtr, "commit");
    else if (actions == AT_FORCE && pusht == PT_NONE)
        cprintf(cbtr, "apply diff");
    else if (actions == AT_FORCE && pusht == PT_COMMIT)
        cprintf(cbtr, "apply");
    else if (actions == AT_DELETE && pusht == PT_COMMIT)
        cprintf(cbtr, "apply delete");
    else
        cprintf(cbtr, "controller commit");
    /* Initiate new transaction.
     * NB: this locks candidate, which always needs to be unlocked, eg by controller_transaction_done
     */
    if ((ret = controller_transaction_new(h, ce, clicon_username_get(h), cbuf_get(cbtr), 1, &ct, &cberr)) < 0)
        goto done;
    if (ret == 0){
        if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cberr))< 0)
            goto done;
        goto ok;
    }
    ct->ct_push_type = pusht;
    ct->ct_actions_type = actions;
    ct->ct_sourcedb = sourcedb;
    sourcedb = NULL;
    /* Mark devices with transaction-id if name matches device pattern */
    if ((ret = xmldb_get_cache(h, "running", &xret, NULL)) < 0)
        goto done;
    if (ret == 0){
        clixon_err(OE_DB, 0, "Error when reading from running_db, unknown error");
        goto done;
    }
    if (devvec_create(h, pattern, xret, nsc, groups, &devvec) < 0)
        goto done;
    /* Skip disabled devices */
    cv = NULL;
    while ((cv = cvec_each(devvec, cv)) != NULL){
        xn = cv_void_get(cv);
        /* Name of device or device-group */
        if ((devname = xml_find_body(xn, "name")) == NULL)
            continue;
        if ((dh = device_handle_find(h, devname)) == NULL){
            if (disabled_devs == NULL && (disabled_devs = cvec_new(0)) == NULL){
                clixon_err(OE_UNIX, errno, "cvec_new");
                goto done;
            }
            if (cvec_add_string(disabled_devs, devname, NULL) < 0){
                clixon_err(OE_UNIX, errno, "cvec_add_string");
                goto done;
            }
            continue;
        }
        if ((body = xml_find_body(xn, "enabled")) == NULL)
            continue;
        if (strcmp(body, "true") != 0){
            if (disabled_devs == NULL && (disabled_devs = cvec_new(0)) == NULL){
                clixon_err(OE_UNIX, errno, "cvec_new");
                goto done;
            }
            if (cvec_add_string(disabled_devs, devname, NULL) < 0){
                clixon_err(OE_UNIX, errno, "cvec_add_string");
                goto done;
            }
            continue;
        }
        if ((ret = device_dead_socket_check(dh, devname)) < 0)
            goto done;
        if (ret == 1){
            if (controller_transaction_device_skip(ct, devname, "closed") < 0)
                goto done;
            continue;
        }
        /* Mark device for diff check; add to device list only if a diff is found */
        device_handle_tid_mark(dh, ct->ct_id);
    }
    /* Start local commit/diff transaction */
    if ((td = transaction_new()) == NULL)
        goto done;
    /* Check local device edits.
     * Diff candidate/running and fill in a diff transaction structure td for future use
     */
    if (devices_diff(h, ct, candidate, td, &closed) < 0)
        goto done;
    /* If a closed device has local changes: transaction fails
     */
    if (closed != NULL){
        devname = device_handle_name_get(closed);
        if (controller_transaction_device_fail(ct, devname, "closed") < 0)
            goto done;
        if (device_error(h, ct, closed, 0, cbret) < 0)
            goto done;
        goto ok;
    }
    /* Process disabled devices: add to transaction only if config changed */
    cv = NULL;
    while ((cv = cvec_each(disabled_devs, cv)) != NULL){
        devname = cv_name_get(cv);
        changed_flag = 0;
        if (device_config_diff(td, devname, &changed_flag) < 0)
            goto done;
        if (changed_flag){
            if (pusht == PT_NONE){
                /* Diff mode: include device so it appears in transaction */
                if (controller_transaction_device_add(ct, devname) < 0)
                    goto done;
            }
            else {
                /* Push mode: skip with warning */
                if (controller_transaction_device_skip(ct, devname, "disabled") < 0)
                    goto done;
            }
        }
        /* No config change: device stays absent from transaction */
    }
    /* Check if any local/meta device fields have changed of selected devices */
    if (devices_local_change(h, td, &changed) < 0)
        goto done;
    if (changed != NULL){
        if (device_error(h, ct, changed, 1, cbret) < 0)
            goto done;
        goto ok;
    }
    /* For diff mode (PT_NONE): pre-populate ct_devices with OPEN changed devices.
     * For push mode (PT_COMMIT): devices are added to ct_devices during push_device_one().
     * Note: for service actions (AT_CHANGE/FORCE with PT_NONE), services have not yet
     * written to the actions db at this point
     */
    if (pusht == PT_NONE){
        if (populate_devices_from_diff(h, ct, td) < 0)
            goto done;
    }
    switch (actions){
    case AT_NONE: /* Bypass actions, directly to push */
        if ((ret = controller_commit_push(h, ct, "running", &cberr)) < 0)
            goto done;
        if (ret == 0){
            if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cberr))< 0)
                goto done;
            if (controller_transaction_done(h, ct, TR_FAILED) < 0)
                goto done;
            goto ok;
        }
        if (controller_transaction_nr_devices(h, ct->ct_id) == 0){
            /* No device started, close transaction */
            if (netconf_operation_failed(cbret, "application", "No changes to push")< 0)
                goto done;
            if (controller_transaction_done(h, ct, TR_FAILED) < 0)
                goto done;
            goto ok;
        }
        break;
    case AT_CHANGE:
    case AT_FORCE:
    case AT_DELETE:
        if (strcmp(ct->ct_sourcedb, "candidate") != 0){ // XXX
            if (netconf_operation_failed(cbret, "application", "Only candidates db supported if actions")< 0)
                goto done;
            if (controller_transaction_done(h, ct, TR_FAILED) < 0)
                goto done;
            goto ok;
        }
	if (pusht == PT_NONE)
	    diff = 1;
        /* Compute diff of candidate, copy to actions, trigger notify
         * If actions setup properly, see commit_push_after_actions() after actions have run */
        if (controller_commit_actions(h, ct, actions, &td, service_instance, diff, candidate) < 0)
            goto done;
        break;
    }
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "<tid xmlns=\"%s\">%" PRIu64"</tid>", CONTROLLER_NAMESPACE, ct->ct_id);
    cprintf(cbret, "</rpc-reply>");
 ok:
    retval = 0;
 done:
    if (td)
        transaction_free1(td, 0);
    if (sourcedb)
        free(sourcedb);
    if (cbtr)
        cbuf_free(cbtr);
    if (cberr)
        cbuf_free(cberr);
    if (devvec)
        cvec_free(devvec);
    if (disabled_devs)
        cvec_free(disabled_devs);
    return retval;
}

/*! Get configuration db of a single device of name 'device-<devname>-<postfix>.xml'
 *
 * Typically this db is retrieved by the pull rpc
 * Should probably be replaced by a more generic function.
 * Possibly just extend get-config with device dbs?";
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, ec client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
rpc_get_device_config(clixon_handle h,
                      cxobj        *xe,
                      cbuf         *cbret,
                      void         *arg,
                      void         *regarg)
{
    int                retval = -1;
    client_entry      *ce = (client_entry *)arg;
    char              *pattern;
    int                groups = 0;
    cvec              *devvec = NULL;
    cg_var            *cv;
    char              *devname;
    cxobj             *xroot = NULL;
    cxobj             *xroot1; /* dont free */
    char              *config_type;
    cvec              *nsc = NULL;
    cxobj             *xret = NULL;
    cxobj             *xn;
    cbuf              *cb = NULL;
    cbuf              *cberr = NULL;
    device_config_type dt;
    char              *candidate = NULL;
    int                ret;

    if ((xn = xml_find(xe, "device")) != NULL)
        ;
    else if ((xn = xml_find(xe, "device-group")) != NULL)
        groups++;
    else {
        if (netconf_operation_failed(cbret, "application", "No device or device-group")< 0)
            goto done;
        goto ok;
    }
    pattern = xml_body(xn);
    config_type = xml_find_body(xe, "config-type");
    dt = device_config_type_str2int(config_type);
    if (dt == DT_CANDIDATE){
        if (xmldb_find_create(h, "candidate", ce->ce_id, NULL, &candidate) < 0)
            goto done;
        if ((ret = xmldb_get_cache(h, candidate, &xret, NULL)) < 0)
            goto done;
    }
    else{
        if ((ret = xmldb_get_cache(h, "running", &xret, NULL)) < 0)
            goto done;
    }
    if (ret == 0){
        clixon_err(OE_DB, 0, "Error when reading from running_db, unknown error");
        goto done;
    }
    if (devvec_create(h, pattern, xret, nsc, groups, &devvec) < 0)
        goto done;
    cv = NULL;
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cb, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cb, "<config xmlns=\"%s\">", CONTROLLER_NAMESPACE);
    cv = NULL;
    while ((cv = cvec_each(devvec, cv)) != NULL){
        xn = cv_void_get(cv);
        if ((devname = xml_find_body(xn, "name")) == NULL)
            continue;
        switch (dt){
        case DT_RUNNING:
        case DT_CANDIDATE:
        case DT_ACTIONS:
            xroot1 = xpath_first(xn, nsc, "config");
            if (clixon_xml2cbuf1(cb, xroot1, 0, 0, NULL, -1, 0, 0, WITHDEFAULTS_REPORT_ALL) < 0)
                goto done;
            break;
        case DT_SYNCED:
        case DT_TRANSIENT:
            if ((ret = device_config_read_cache(h, devname, config_type, &xroot, &cberr)) < 0)
                goto done;
            if (ret == 0){
                if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cberr))< 0)
                    goto done;
                goto ok;
            }
            if (clixon_xml2cbuf1(cb, xroot, 0, 0, NULL, -1, 0, 0, WITHDEFAULTS_EXPLICIT) < 0)
                goto done;
            if (xroot)
                xroot = NULL;
            break;
        }
    }
    cprintf(cb, "</config>");
    cprintf(cb, "</rpc-reply>");
    cprintf(cbret, "%s", cbuf_get(cb));
 ok:
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    if (cberr)
        cbuf_free(cberr);
    if (devvec)
        cvec_free(devvec);
    if (xroot)
        xml_free(xroot);
    return retval;
}

/*! Change connection of single device
 *
 * @param[in]  h         Clixon handle
 * @param[in]  xn        RPC XML
 * @param[in]  ct        Controller transaction
 * @param[in]  operation CLOSE/OPEN/RECONNECT
 * @param[in]  dh        Device handle
 * @param[in]  enabled   Device is enabled
 * @param[out] tmpdev    Set if tmpdev datastore for device commits
 * @param[out] cbret     Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @retval     1         OK, continue
 * @retval     0         OK, skip
 * @retval    -1         Error
 */
static int
connection_change_one(clixon_handle           h,
                      cxobj                  *xn,
                      controller_transaction *ct,
                      const char             *operation,
                      int                    *tmpdev,
                      cbuf                   *cbret)
{
    int           retval = -1;
    char         *devname;
    device_handle dh;
    char         *body;
    int           enabled;
    char         *reason = NULL;
    int           ret;

    if ((devname = xml_find_body(xn, "name")) == NULL){
        clixon_err(OE_NETCONF, 0, "name not found");
        goto done;
    }
    if ((body = xml_find_body(xn, "enabled")) == NULL){
        clixon_err(OE_NETCONF, 0, "enabled not found");
        goto done;
    }
    enabled = strcmp(body, "true")==0;
    dh = device_handle_find(h, devname);
    /* @see clixon-controller.yang connection-operation */
    if (strcmp(operation, "CLOSE") == 0){
        if (!enabled){
            if (controller_transaction_device_skip(ct, devname, "disabled") < 0)
                goto done;
        }
        /* Close if there is a handle and it is OPEN */
        else if (dh != NULL && device_handle_conn_state_get(dh) == CS_OPEN){
            if (device_close_connection(dh, "User request") < 0)
                goto done;
            if (controller_transaction_device_add(ct, devname) < 0)
                goto done;
        }
        else {
            if (controller_transaction_device_skip(ct, devname, "closed") < 0)
                goto done;
        }
    }
    else if (strcmp(operation, "OPEN") == 0){
        /* Skip if disabled */
        if (enabled == 0){
            if (controller_transaction_device_skip(ct, devname, "disabled") < 0)
                goto done;
        }
        /* Open if enabled and handle does not exist or it exists and is closed  */
        else if (dh == NULL || device_handle_conn_state_get(dh) == CS_CLOSED){
            if ((ret = controller_connect(h, xn, ct, &reason)) < 0)
                goto done;
            if (ret == 0){
                if (netconf_operation_failed(cbret, "application", "%s", reason)< 0)
                    goto done;
                goto ok;
            }
            (*tmpdev)++;
        }
    }
    else if (strcmp(operation, "RECONNECT") == 0){
        /* First close it if there is a handle and it is OPEN */
        if (dh != NULL && device_handle_conn_state_get(dh) == CS_OPEN){
            if (device_close_connection(dh, "User request") < 0)
                goto done;
        }
        /* Skip reconnect if disabled */
        if (enabled == 0){
            if (controller_transaction_device_skip(ct, devname, "disabled") < 0)
                goto done;
        }
        /* Then open if enabled */
        else {
            if ((ret = controller_connect(h, xn, ct, &reason)) < 0)
                goto done;
            if (ret == 0){
                if (netconf_operation_failed(cbret, "application", "%s", reason)< 0)
                    goto done;
                goto ok;
            }
            (*tmpdev)++;
        }
    }
    else {
        clixon_err(OE_NETCONF, 0, "%s is not a connection-operation", operation);
        goto done;
    }
    clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_DETAIL, "%s connection op:%s", devname, operation);
    retval = 1;
 done:
    if (reason)
        free(reason);
    return retval;
 ok:
    retval = 0;
    goto done;
}

/*! Change connection of devices
 *
 * If closed due to error it may need to be cleared and reconnected
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, ec client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
rpc_connection_change(clixon_handle h,
                      cxobj        *xe,
                      cbuf         *cbret,
                      void         *arg,
                      void         *regarg)
{
    client_entry           *ce = (client_entry *)arg;
    int                     retval = -1;
    char                   *pattern = NULL;
    int                     groups = 0;
    cxobj                  *xret = NULL;
    cxobj                  *xn;
    cvec                   *nsc = NULL;
    cvec                   *devvec = NULL;
    cg_var                 *cv;
    controller_transaction *ct = NULL;
    char                   *operation;
    cbuf                   *cberr = NULL;
    cbuf                   *cbtr = NULL;
    int                     tmpdev = 0;
    int                     ret;

    clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_DETAIL, "");
    if ((xn = xml_find(xe, "device")) != NULL)
        ;
    else if ((xn = xml_find(xe, "device-group")) != NULL)
        groups++;
    else {
        if (netconf_operation_failed(cbret, "application", "No device or device-group")< 0)
            goto done;
        goto ok;
    }
    pattern = xml_body(xn);
    operation = xml_find_body(xe, "operation");
    if ((cbtr = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cbtr, "connection %s", operation);
    if ((ret = controller_transaction_new(h, ce, clicon_username_get(h), cbuf_get(cbtr), 1, &ct, &cberr)) < 0)
        goto done;
    if (ret == 0){
        if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cberr))< 0)
            goto done;
        goto ok;
    }
    if (xmldb_get_cache(h, "running", &xret, NULL) < 0)
        goto done;
    if (devvec_create(h, pattern, xret, nsc, groups, &devvec) < 0)
        goto done;
    cv = NULL;
    while ((cv = cvec_each(devvec, cv)) != NULL){
        xn = cv_void_get(cv);
        if ((ret = connection_change_one(h, xn, ct, operation, &tmpdev, cbret)) < 0)
            goto done;
        if (ret == 0) // XXX: Return value has not been checked before
            goto ok;
    }
    /* Initiate tmpdev datastore for device commits */
    if (tmpdev) {
        /* Possibly only copy files / dir */
        if (xmldb_db_reset(h, "tmpdev") < 0) /* Requires root access */
            goto done;
        if (xmldb_copy(h, "running", "tmpdev") < 0)
            goto done;
    }
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "<tid xmlns=\"%s\">%" PRIu64"</tid>", CONTROLLER_NAMESPACE, ct->ct_id);
    cprintf(cbret, "</rpc-reply>");
    /* No device started, close transaction */
    if (controller_transaction_nr_devices(h, ct->ct_id) == 0){
        if (controller_transaction_done(h, ct, TR_SUCCESS) < 0)
            goto done;
    }
 ok:
    retval = 0;
 done:
    if (cbtr)
        cbuf_free(cbtr);
    if (cberr)
        cbuf_free(cberr);
    if (devvec)
        cvec_free(devvec);
    return retval;
}

/*! Terminate an ongoing transaction with an error condition
 *
 * If closed due to error it may need to be cleared and reconnected
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, ec client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
rpc_transaction_error(clixon_handle h,
                      cxobj        *xe,
                      cbuf         *cbret,
                      void         *arg,
                      void         *regarg)
{
    int                     retval = -1;
    char                   *tidstr;
    char                   *origin;
    char                   *reason;
    uint64_t                tid;
    controller_transaction *ct;
    int                     ret;

    clixon_debug(CLIXON_DBG_CTRL, "");
    if ((tidstr = xml_find_body(xe, "tid")) == NULL){
        if (netconf_operation_failed(cbret, "application", "No tid")< 0)
            goto done;
        goto ok;
    }
    if ((ret = parse_uint64(tidstr, &tid, NULL)) < 0)
        goto done;
    if (ret == 0){
        if (netconf_operation_failed(cbret, "application", "Invalid tid")< 0)
            goto done;
        goto ok;
    }
    if ((ct = controller_transaction_find(h, tid)) == NULL){
        if (netconf_operation_failed(cbret, "application", "No such transaction")< 0)
            goto done;
        goto ok;
    }
    switch (ct->ct_state){
    case TS_RESOLVED:
    case TS_INIT:
    case TS_ACTIONS:
        break;
    case TS_DONE:
        if (netconf_operation_failed(cbret, "application", "Transaction already completed") < 0)
            goto done;
        goto ok;
        break;
    }
    origin = xml_find_body(xe, "origin");
    reason = xml_find_body(xe, "reason");
    if (controller_transaction_failed(h, tid, ct, NULL, TR_FAILED_DEV_IGNORE, origin, reason) < 0)
        goto done;
    if (controller_transaction_done(h, ct, TR_FAILED) < 0)
        goto done;
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "<ok/>");
    cprintf(cbret, "</rpc-reply>");
 ok:
    retval = 0;
 done:
    return retval;
}

/*! Action scripts signal to backend that all actions are completed
 *
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, ec client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
rpc_transactions_actions_done(clixon_handle h,
                              cxobj        *xe,
                              cbuf         *cbret,
                              void         *arg,
                              void         *regarg)
{
    int                     retval = -1;
    char                   *tidstr;
    uint64_t                tid;
    controller_transaction *ct;
    cbuf                   *cberr = NULL;
    cbuf                   *cberr2 = NULL;
    char                   *candidate = NULL;
    int                     ret;
    struct timeval          tv0;
    struct timeval          tv1;
    struct timeval          tvdiff;

    if ((tidstr = xml_find_body(xe, "tid")) == NULL){
        if (netconf_operation_failed(cbret, "application", "No tid")< 0)
            goto done;
        goto ok;
    }
    if ((ret = parse_uint64(tidstr, &tid, NULL)) < 0)
        goto done;
    if (ret == 0){
        if (netconf_operation_failed(cbret, "application", "Invalid tid")< 0)
            goto done;
        goto ok;
    }
    if ((ct = controller_transaction_find(h, tid)) == NULL){
        if (netconf_operation_failed(cbret, "application", "No such transaction")< 0)
            goto done;
        goto ok;
    }
    clixon_debug(CLIXON_DBG_CTRL, "%s %s", tidstr, ct->ct_description);
    gettimeofday(&tv0, NULL);
    timersub(&tv0, &ct->ct_timestamp, &tvdiff);
    clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_TIMING, "%" PRIu64 ": actions round-trip (notify->done): %ld.%03lds",
                 tid, tvdiff.tv_sec, tvdiff.tv_usec/1000);
    if (xmldb_find_create(h, "candidate", ct->ct_client_id, NULL, &candidate) < 0)
        goto done;
    switch (ct->ct_state){
    case TS_RESOLVED:
    case TS_INIT:
        if (netconf_operation_failed(cbret, "application", "Transaction in unexpected state") < 0)
            goto done;
        break;
    case TS_ACTIONS:
        service_timeout_unregister(ct);
        cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
        cprintf(cbret, "<ok/>");
        cprintf(cbret, "</rpc-reply>");
        /* Validate db, second time, after services modification.
         * First is made in rpc_controller_commit.
         * Third is made in CS_PUSH_VALIDATE/WAIT state in device_state_handler
         */
        if ((cberr = cbuf_new()) == NULL){
            clixon_err(OE_UNIX, errno, "cbuf_new");
            goto done;
        }
        gettimeofday(&tv0, NULL);
        if ((ret = candidate_validate(h, "actions", cberr)) < 0)
            goto done;
        gettimeofday(&tv1, NULL);
        timersub(&tv1, &tv0, &tvdiff);
        clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_TIMING, "%" PRIu64 ": actions validate: %ld.%03lds",
                     tid, tvdiff.tv_sec, tvdiff.tv_usec/1000);
        if (ret == 0){
            if ((cberr2 = cbuf_new()) == NULL){
                clixon_err(OE_UNIX, errno, "cbuf_new");
                goto done;
            }
            if ((ct->ct_origin = strdup("controller")) == NULL){
                clixon_err(OE_UNIX, errno, "strdup");
                goto done;
            }
            if (netconf_cbuf_err2cb(h, cberr, cberr2) < 0)
                goto done;
            if ((ct->ct_reason = strdup(cbuf_get(cberr2))) == NULL){
                clixon_err(OE_UNIX, errno, "strdup");
                goto done;
            }
            if (controller_transaction_done(h, ct, TR_FAILED) < 0)
                goto done;
            break;
        }
        controller_transaction_state_set(ct, TS_INIT, -1); /* Multiple actions */
        /* Put the entries the services re-created back where the strip took them from */
        if (service_positions_restore(h, ct) < 0)
            goto done;
        /* Start device push process: compute diff send edit-configs */
        if (commit_push_after_actions(h, ct, candidate) < 0)
            goto done;
        break;
    case TS_DONE:
        if (netconf_operation_failed(cbret, "application", "Transaction already completed(timeout?)") < 0)
            goto done;
        break;
    }
 ok:
    retval = 0;
 done:
    if (cberr)
        cbuf_free(cberr);
    if (cberr2)
        cbuf_free(cberr2);
    return retval;
}

/*! Collect result from a device-rpc and remove data when collected
 *
 * Also honor NACM read access, that is remove data that violates NACM read access
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval      0      OK
 * @retval     -1      Error
 */
static int
rpc_device_rpc_result(clixon_handle h,
                      cxobj        *xe,
                      cbuf         *cbret,
                      void         *arg,
                      void         *regarg)
{
    int                     retval = -1;
    char                   *tidstr;
    uint64_t                tid;
    controller_transaction *ct;
    int                     ret;

    clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_DETAIL, "");
    if ((tidstr = xml_find_body(xe, "tid")) == NULL){
        if (netconf_operation_failed(cbret, "application", "No tid")< 0)
            goto done;
        goto ok;
    }
    if ((ret = parse_uint64(tidstr, &tid, NULL)) < 0)
        goto done;
    if (ret == 0){
        if (netconf_operation_failed(cbret, "application", "Invalid tid")< 0)
            goto done;
        goto ok;
    }
    if ((ct = controller_transaction_find(h, tid)) == NULL){
        if (netconf_operation_failed(cbret, "application", "No such transaction")< 0)
            goto done;
        goto ok;
    }
    if (controller_transaction_result_get(h, ct, cbret) < 0)
        goto done;
 ok:
    retval = 0;
 done:
    return retval;
}

/*! Do NACM read data check, remove violating nodes
 *
 * @param[in]  h     Clixon handle
 * @param[in]  xt    XML top
 * @param[in]  xpath XPath
 * @retval      0    OK
 * @retval     -1    Error
 * see code in backend_get.c
 * get_common(), get_nacm_and_reply()
  *
 */
static int
datastore_diff_nacm_read(clixon_handle h,
                         cxobj        *xt,
                         const char   *xpath)
{
    int     retval = -1;
    cxobj  *xnacm;
    char   *username;

    xnacm = clicon_nacm_cache(h);
    username = clicon_username_get(h);
    if (xnacm != NULL){ /* Do NACM validation */
        /* NACM datanode/module purge read access violation */
        if (nacm_datanode_read1(h, xt, username, xnacm) < 0)
            goto done;
    }
    retval = 0;
 done:
    return retval;
}

/*! Given two datastores and xpath, return diff in textual form
 *
 * @param[in]   h      Clixon handle
 * @param[in]   xpath  XPath note
 * @param[in]   db1    First datastore
 * @param[in]   db2    Second datastore
 * @param[in]   format Format of diff
 * @param[out]  cbret  CLIgen buff with NETCONF reply
 * @retval      0      OK
 * @retval     -1      Error
 * @see datastore_diff_device   for intra-device diff
 */
static int
datastore_diff_dsref(clixon_handle    h,
                     const char      *xpath,
                     const char      *db1,
                     const char      *db2,
                     enum format_enum format,
                     cbuf            *cbret)
{
    int     retval = -1;
    cbuf   *cb = NULL;
    cxobj  *xt1 = NULL;
    cxobj  *xt2 = NULL;
    cxobj  *x1;
    cxobj  *x2;

    if (xmldb_get_cache(h, db1, &xt1, NULL) < 0)
        goto done;
    if (datastore_diff_nacm_read(h, xt1, xpath) < 0)
        goto done;
    if (xpath)
        x1 = xpath_first(xt1, NULL, "%s", xpath);
    else
        x1 = xt1;
    if (xmldb_get_cache(h, db2, &xt2, NULL) < 0)
        goto done;
    if (datastore_diff_nacm_read(h, xt2, xpath) < 0)
        goto done;
    if (xpath)
        x2 = xpath_first(xt2, NULL, "%s", xpath);
    else
        x2 = xt2;
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    switch (format){
    case FORMAT_XML:
        if (clixon_xml_diff2cbuf(cb, x1, x2) < 0)
            goto done;
        break;
    case FORMAT_TEXT:
        if (clixon_text_diff2cbuf(cb, x1, x2) < 0)
            goto done;
        break;
    case FORMAT_JSON:
    case FORMAT_CLI:
    default:
        break;
    }
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "<diff xmlns=\"%s\">", CONTROLLER_NAMESPACE);
    xml_chardata_cbuf_append(cbret, 0, cbuf_get(cb));
    cprintf(cbret, "</diff>");
    cprintf(cbret, "</rpc-reply>");
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    return retval;
}

/*! Given a device pattern, return diff in textual form between different device configs
 *
 * That is diff of configs for same device, only different variants, eg synced, transient, running, etc
 * @param[in]   h       Clixon handle
 * @param[in]   groups  0: device pattern, 1: device-group pattern
 * @param[in]   pattern Glob pattern for selecting devices
 * @param[in]   dt1     Type of device config 1
 * @param[in]   dt2     Type of device config 2
 * @param[in]   format  Format of diff
 * @param[in]   ceid    Client/session id
 * @param[out]  cbret   CLIgen buff with NETCONF reply
 * @retval      0       OK
 * @retval     -1       Error
 * @see datastore_diff_dsref   For inter-datastore diff
 */
static int
datastore_diff_device(clixon_handle      h,
                      int                groups,
                      const char        *pattern,
                      device_config_type dt1,
                      device_config_type dt2,
                      enum format_enum   format,
                      uint32_t           ceid,
                      cbuf              *cbret)
{
    int                 retval = -1;
    cbuf               *cbxpath = NULL;
    cbuf               *cberr = NULL;
    cbuf               *cb = NULL;
    cxobj              *x1;
    cxobj              *x2;
    cxobj              *x1m = NULL; /* malloced */
    cxobj              *x2m = NULL;
    cvec               *nsc = NULL;
    cxobj              *xret = NULL;
    cxobj              *x1ret = NULL;
    cxobj              *x2ret = NULL;
    cvec               *devvec = NULL;
    cg_var             *cv;
    char               *devname;
    cxobj              *xdev;
    device_handle       dh;
    char               *ct;
    char               *db;
    char               *body;
    int                 ret;
    int                 is_disabled;
    device_config_type  dt1_use;
    device_config_type  dt2_use;

    if ((cbxpath = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    if (xmldb_get_cache(h, "running", &xret, NULL) < 0)
        goto done;
    if (datastore_diff_nacm_read(h, xret, NULL) < 0)
        goto done;
    if (devvec_create(h, pattern, xret, nsc, groups, &devvec) < 0)
        goto done;
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cv = NULL;
    while ((cv = cvec_each(devvec, cv)) != NULL){
        xdev = cv_void_get(cv);
        if ((devname = xml_find_body(xdev, "name")) == NULL)
            continue;
        body = xml_find_body(xdev, "enabled");
        is_disabled = (body != NULL && strcmp(body, "true") != 0);
        dt1_use = dt1;
        dt2_use = dt2;
        /* Skip enabled-but-closed devices: they appear as SKIPPED in the transaction warning.
         */
        if (is_disabled){
            if (dt1_use == DT_TRANSIENT || dt2_use == DT_TRANSIENT)
                continue;
        }
        else {
            /* device is enabled: skip if not OPEN */
            if ((dh = device_handle_find(h, devname)) == NULL ||
                device_handle_conn_state_get(dh) != CS_OPEN){
                continue;
            }
        }
        x1 = x1m = NULL;
        switch (dt1_use){
        case DT_RUNNING:
            cbuf_reset(cbxpath);
            cprintf(cbxpath, "devices/device[name='%s']/config", devname);
            if (xmldb_get_cache(h, "running", &x1ret, NULL) < 0)
                goto done;
            if (datastore_diff_nacm_read(h, x1ret, NULL) < 0)
                goto done;
            x1 = xpath_first(x1ret, nsc, "%s", cbuf_get(cbxpath));
            break;
        case DT_CANDIDATE:
            cbuf_reset(cbxpath);
            cprintf(cbxpath, "devices/device[name='%s']/config", devname);
            db = NULL;
            if (xmldb_find_create(h, "candidate", ceid, NULL, &db) < 0)
                goto done;
            if (db == NULL){
                clixon_err(OE_DB, 0, "No candidate");
                goto done;
            }
            if (xmldb_get_cache(h, db, &x1ret, NULL) < 0)
                goto done;
            x1 = xpath_first(x1ret, nsc, "%s", cbuf_get(cbxpath));
            break;
        case DT_ACTIONS:
            cbuf_reset(cbxpath);
            cprintf(cbxpath, "devices/device[name='%s']/config", devname);
            if (xmldb_get_cache(h, "actions", &x1ret, NULL) < 0)
                goto done;
            if (datastore_diff_nacm_read(h, x1ret, NULL) < 0)
                goto done;
            x1 = xpath_first(x1ret, nsc, "%s", cbuf_get(cbxpath));
            break;
        case DT_SYNCED:
        case DT_TRANSIENT:
            ct = device_config_type_int2str(dt1_use);
            if ((ret = device_config_read_cache(h, devname, ct, &x1m, &cberr)) < 0)
                goto done;
            if (ret == 0){
                if (is_disabled){
                    /* SYNCED not available for disabled device: skip silently */
                    if (cberr){ cbuf_free(cberr); cberr = NULL; }
                    continue;
                }
                cbuf_reset(cbret);
                if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cberr))< 0)
                    goto done;
                goto ok;
            }
            if (datastore_diff_nacm_read(h, x1m, NULL) < 0)
                goto done;
            x1 = x1m;
            break;
        }
        x2 = x2m = NULL;
        switch (dt2_use){
        case DT_RUNNING:
            cbuf_reset(cbxpath);
            cprintf(cbxpath, "devices/device[name='%s']/config", devname);
            if (xmldb_get_cache(h, "running", &x2ret, NULL) < 0)
                goto done;
            if (datastore_diff_nacm_read(h, x2ret, NULL) < 0)
                goto done;
            x2 = xpath_first(x2ret, nsc, "%s", cbuf_get(cbxpath));
            break;
        case DT_CANDIDATE:
            cbuf_reset(cbxpath);
            cprintf(cbxpath, "devices/device[name='%s']/config", devname);
            db = NULL;
            if (xmldb_find_create(h, "candidate", ceid, NULL, &db) < 0)
                goto done;
            if (db == NULL){
                clixon_err(OE_DB, 0, "No candidate");
                goto done;
            }
            if (xmldb_get_cache(h, db, &x2ret, NULL) < 0)
                goto done;
            if (datastore_diff_nacm_read(h, x2ret, NULL) < 0)
                goto done;
            x2 = xpath_first(x2ret, nsc, "%s", cbuf_get(cbxpath));
            break;
        case DT_ACTIONS:
            cbuf_reset(cbxpath);
            cprintf(cbxpath, "devices/device[name='%s']/config", devname);
            if (xmldb_get_cache(h, "actions", &x2ret, NULL) < 0)
                goto done;
            if (datastore_diff_nacm_read(h, x2ret, NULL) < 0)
                goto done;
            x2 = xpath_first(x2ret, nsc, "%s", cbuf_get(cbxpath));
            break;
        case DT_SYNCED:
        case DT_TRANSIENT:
            ct = device_config_type_int2str(dt2_use);
            if ((ret = device_config_read_cache(h, devname, ct, &x2m, &cberr)) < 0)
                goto done;
            if (ret == 0){
                if (is_disabled){
                    /* SYNCED not available for disabled device: skip silently */
                    if (cberr){ cbuf_free(cberr); cberr = NULL; }
                    continue;
                }
                cbuf_reset(cbret);
                if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cberr))< 0)
                    goto done;
                goto ok;
            }
            if (datastore_diff_nacm_read(h, x2m, NULL) < 0)
                goto done;
            x2 = x2m;
            break;
        }
        switch (format){
        case FORMAT_XML:
            cbuf_reset(cb);
            if (clixon_xml_diff2cbuf(cb, x1, x2) < 0)
                goto done;
            if (cbuf_len(cb)){
                cprintf(cbret, "<diff xmlns=\"%s\">", CONTROLLER_NAMESPACE);
                cprintf(cbret, "%s:\n", devname);
                xml_chardata_cbuf_append(cbret, 0, cbuf_get(cb));
                cprintf(cbret, "</diff>");
            }
            break;
        case FORMAT_TEXT:
            cbuf_reset(cb);
            if (clixon_text_diff2cbuf(cb, x1, x2) < 0)
                goto done;
            if (cbuf_len(cb)){
                cprintf(cbret, "<diff xmlns=\"%s\">", CONTROLLER_NAMESPACE);
                cprintf(cbret, "%s:\n", devname);
                xml_chardata_cbuf_append(cbret, 0, cbuf_get(cb));
                cprintf(cbret, "</diff>");
            }
            break;
        case FORMAT_JSON:
        case FORMAT_CLI:
        default:
            break;
        }
        if (x1m)
            x1m = NULL;
        if (x2m)
            x2m = NULL;
        if (x1ret)
            x1ret = NULL;
        if (x2ret)
            x2ret = NULL;
    }
    cprintf(cbret, "</rpc-reply>");
 ok:
    retval = 0;
 done:
    if (x1m)
        xml_free(x1m);
    if (x2m)
        xml_free(x2m);
    if (devvec)
        cvec_free(devvec);
    if (cberr)
        cbuf_free(cberr);
    if (cb)
        cbuf_free(cb);
    if (cbxpath)
        cbuf_free(cbxpath);
    return retval;
}

/*! Compare two data-stores by returning a diff-list in XML
 *
 * Compare two data-stores by returning a diff-list in XML.
 * There are two variants:
 *  1) Regular datastore references, such as running/candidate according to ietf-datastores YANG
 *  2) Clixon-controller specific device datastores
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
rpc_datastore_diff(clixon_handle h,
                   cxobj        *xe,
                   cbuf         *cbret,
                   void         *arg,
                   void         *regarg)
{
    int                retval = -1;
    client_entry      *ce = (client_entry *)arg;
    char              *ds1;
    char              *ds2;
    char              *id1 = NULL;
    char              *id2 = NULL;
    char              *db1 = NULL;
    char              *db2 = NULL;
    device_config_type dt1;
    device_config_type dt2;
    char              *xpath;
    char              *pattern;
    char              *formatstr;
    enum format_enum   format = FORMAT_XML;
    cxobj             *xn;
    int                groups = 0;

    clixon_debug(CLIXON_DBG_CTRL|CLIXON_DBG_DETAIL, "");
    if ((formatstr = xml_find_body(xe, "format")) != NULL){
        if ((int)(format = format_str2int(formatstr)) < 0){
            clixon_err(OE_PLUGIN, 0, "Not valid format: %s", formatstr);
            goto done;
        }
        if (format != FORMAT_XML && format != FORMAT_TEXT){
            if (netconf_operation_failed(cbret, "application", "Format not supported")< 0)
                goto done;
            goto ok;
        }
    }
    if ((ds1 = xml_find_body(xe, "dsref1")) != NULL){ /* Regular datastores */
        xpath = xml_find_body(xe, "xpath");
        if (nodeid_split(ds1, NULL, &id1) < 0)
            goto done;
        // id1 -> candidate
        if ((ds2 = xml_find_body(xe, "dsref2")) == NULL){
            if (netconf_operation_failed(cbret, "application", "No dsref2")< 0)
                goto done;
            goto ok;
        }
        if (nodeid_split(ds2, NULL, &id2) < 0)
            goto done;
        // id2 -> candidate
        if (xmldb_find_create(h, id1, ce->ce_id, NULL, &db1) < 0)
            goto done;
        if (xmldb_find_create(h, id2, ce->ce_id, NULL, &db2) < 0)
            goto done;
        clixon_debug(CLIXON_DBG_CTRL, "diff: %s vs %s", db1, db2);
        if (datastore_diff_dsref(h, xpath, db1, db2, format, cbret) < 0)
            goto done;
    }
    else{ /* Device specific datastores */
        if ((xn = xml_find(xe, "device")) != NULL)
            ;
        else if ((xn = xml_find(xe, "device-group")) != NULL)
            groups++;
        else {
            if (netconf_operation_failed(cbret, "application", "No device or device-group")< 0)
                goto done;
            goto ok;
        }
        pattern = xml_body(xn);
        if ((ds1 = xml_find_body(xe, "config-type1")) == NULL){
            if (netconf_operation_failed(cbret, "application", "No config-type1")< 0)
                goto done;
            goto ok;
        }
        if ((dt1 = device_config_type_str2int(ds1)) == -1){
            if (netconf_operation_failed(cbret, "application", "Unexpected config-type")< 0)
                goto done;
            goto ok;
        }
        if ((ds2 = xml_find_body(xe, "config-type2")) == NULL){
            if (netconf_operation_failed(cbret, "application", "No config-type1")< 0)
                goto done;
            goto ok;
        }
        if ((dt2 = device_config_type_str2int(ds2)) == -1){
            if (netconf_operation_failed(cbret, "application", "Unexpected config-type")< 0)
                goto done;
            goto ok;
        }
        clixon_debug(CLIXON_DBG_CTRL, "%s diff: %s vs %s", pattern, ds1, ds2);
        if (datastore_diff_device(h, groups, pattern, dt1, dt2, format, ce->ce_id, cbret) < 0)
            goto done;
    }
 ok:
    retval = 0;
 done:
    if (id1)
        free(id1);
    if (id2)
        free(id2);
    return retval;
}

/*! Transform XML of variables to cligen variable vector
 *
 * @param[in]  xvars  XML tree on the form: variables/variable/name,value
 * @param[out] cvv0   Cvec, free with cvec_free
 * @retval     0      OK
 * @retval    -1      Error
 */
static int
xvars2cvv(cxobj *xvars,
          cvec **cvv0)
{
    int    retval = -1;
    cxobj *xv;
    char  *name;
    char  *value;
    cvec  *cvv = NULL;
    int    ix;

    if ((cvv = cvec_new(0)) == NULL){
        clixon_err(OE_UNIX, errno, "cvec_new");
        goto done;
    }
    ix = 0;
    while ((xv = xml_child_iter(xvars, &ix, CX_ELMNT)) != NULL) {
        name = xml_find_body(xv, "name");
        value = xml_find_body(xv, "value");
        if (cvec_add_string(cvv, name, value) < 0){
            clixon_err(OE_UNIX, errno, "cvec_add_string");
            goto done;
        }
    }
    *cvv0 = cvv;
    retval = 0;
 done:
    return retval;
}

/*! Apply config-template
 *
 * @param[in]  h       Clixon handle
 * @param[in]  xn      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, eg client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 * @see rpc_device_rpc_template_apply  RPC template
 */
static int
rpc_device_config_template_apply(clixon_handle h,
                                 cxobj        *xe,
                                 cbuf         *cbret,
                                 void         *arg,
                                 void         *regarg)
{
    int           retval = -1;
    client_entry *ce = (client_entry *)arg;
    cxobj        *xret = NULL;
    cvec         *nsc = NULL;
    int           groups = 0;
    cvec         *devvec = NULL;
    cg_var       *cv;
    cxobj        *xn;
    char         *tmplname;
    cxobj        *xtmpl;
    cxobj        *xvars;
    cxobj        *xvars0;
    cvec         *cvv = NULL;
    cxobj        *xv;
    char         *varname;
    char         *devname;
    char         *pattern;
    cxobj        *xerr = NULL;
    cxobj        *xtc = NULL;
    cxobj        *xroot = NULL;
    cxobj        *xmnt = NULL;
    cxobj        *x;
    cbuf         *cb = NULL;
    device_handle dh;
    yang_stmt    *yspec0;
    yang_stmt    *yspec1;
    char         *candidate = NULL;
    int           ix;
    int           ret;
    struct timeval t0;
    struct timeval t1;
    struct timeval tdiff;

    clixon_debug(CLIXON_DBG_CTRL, "");
    yspec0 = clicon_dbspec_yang(h);
    if (xmldb_find_create(h, "candidate", ce->ce_id, NULL, &candidate) < 0)
        goto done;
    /* get template and device names
     * XXX: Destructively substitutes in xml_template_apply
     */
    if (xmldb_get0(h, "running", YB_MODULE, nsc, "devices", 1, WITHDEFAULTS_REPORT_ALL, &xret, NULL, NULL) < 0)
        goto done;
    if ((tmplname = xml_find_body(xe, "template")) == NULL){
        if (netconf_operation_failed(cbret, "application", "No template in rpc")< 0)
            goto done;
        goto ok;
    }
    if ((xtmpl = xpath_first_name(xret, nsc, "devices/template", "name", tmplname, "/config")) == NULL){
        if (netconf_operation_failed(cbret, "application", "Template not found")< 0)
            goto done;
        goto ok;
    }
    if ((xn = xml_find(xe, "device")) != NULL)
        ;
    else if ((xn = xml_find(xe, "device-group")) != NULL)
        groups++;
    else {
        if (netconf_operation_failed(cbret, "application", "No device or device-group")< 0)
            goto done;
        goto ok;
    }
    pattern = xml_body(xn);
    xvars = xml_find_type(xe, NULL, "variables", CX_ELMNT);
    xvars0 = xpath_first_name(xret, nsc, "devices/template", "name", tmplname, "/variables");
    /* Match actual parameters in xvars with formal paremeters in xvars0 */
    ix = 0;
    while ((xv = xml_child_iter(xvars, &ix, CX_ELMNT)) != NULL) {
        varname = xml_find_body(xv, "name");
        if (xpath_first_name(xvars0, nsc, "variable", "name", varname, NULL) == NULL){
            if (netconf_unknown_element(cbret, "application", varname, "No such template variable")< 0)
                goto done;
            goto ok;
        }
    }
    ix = 0;
    while ((xv = xml_child_iter(xvars0, &ix, CX_ELMNT)) != NULL) {
        varname = xml_find_body(xv, "name");
        if (xpath_first_name(xvars, nsc, "variable", "name", varname, NULL) == NULL){
            if (netconf_missing_element(cbret, "application", varname, "Template variable")< 0)
                goto done;
            goto ok;
        }
    }
    if (xvars2cvv(xvars, &cvv) < 0)
        goto done;
    /* Destructively substitute variables in xtempl
     * Maybe work on a copy instead?
     */
    if (cvv && xml_apply(xtmpl, CX_ELMNT, xml_template_apply, cvv) < 0)
        goto done;
    if (xml_sort_recurse(xtmpl) < 0)
        goto done;
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    cprintf(cb, "<devices xmlns=\"%s\" xmlns:%s=\"%s\" %s:operation=\"merge\">",
            CONTROLLER_NAMESPACE,
            NETCONF_BASE_PREFIX, NETCONF_BASE_NAMESPACE, NETCONF_BASE_PREFIX);
    if (devvec_create(h, pattern, xret, nsc, groups, &devvec) < 0)
        goto done;
    cv = NULL;
    while ((cv = cvec_each(devvec, cv)) != NULL){
        xn = cv_void_get(cv);
        if ((devname = xml_find_body(xn, "name")) == NULL)
            continue;
        if ((dh = device_handle_find(h, devname)) == NULL)
            continue;
        if (device_state_mount_point_get(devname, yspec0, &xroot, &xmnt) < 0)
            goto done;
        yspec1 = NULL;
        if (controller_mount_yspec_get(h, devname, &yspec1) < 0)
            goto done;
        if (yspec1 == NULL){
            device_close_connection(dh, "No YANGs available");
            goto done;
        }
        gettimeofday(&t0, NULL);
        if ((xtc = xml_dup(xtmpl)) == NULL)
            goto done;
        if ((ret = xml_bind_yang(h, xtc, YB_MODULE, yspec1, 0, &xerr)) < 0)
            goto done;
        if (ret == 0){
            if (clixon_xml2cbuf1(cbret, xerr, 0, 0, NULL, -1, 0, 0, WITHDEFAULTS_REPORT_ALL) < 0)
                goto done;
            goto ok;
        }
        while ((x = xml_child_i_type(xtc, 0, CX_ELMNT)) != NULL) {
            if (xml_addsub(xmnt, x) < 0)
                goto done;
        }
        if ((ret = xmldb_put(h, candidate, OP_MERGE, xroot, NULL, cbret)) < 0)
            goto done;
        if (ret == 0)
            goto ok;
        gettimeofday(&t1, NULL);
        timersub(&t1, &t0, &tdiff);
        clixon_debug(CLIXON_DBG_CTRL | CLIXON_DBG_TIMING, "%s: config-template apply: %ld.%03lds",
                     devname, tdiff.tv_sec, tdiff.tv_usec/1000);
        xml_rm(xroot);
        if (xtc){
            xml_free(xtc);
            xtc = NULL;
        }
        if (xroot){
            xml_free(xroot);
            xroot = NULL;
        }
    }
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "<ok/>");
    cprintf(cbret, "</rpc-reply>");
 ok:
    retval = 0;
 done:
    if (cvv)
        cvec_free(cvv);
    if (cb)
        cbuf_free(cb);
    if (xret)
        xml_free(xret);
    if (xerr)
        xml_free(xerr);
    if (xtc)
        xml_free(xtc);
    if (xroot)
        xml_free(xroot);
    if (devvec)
        cvec_free(devvec);
    return retval;
}

/*! Send generic RPC to device within rpc transaction
 *
 * @param[in]  h        Clixon handle
 * @param[in]  dh       Device handle
 * @param[in]  tid      Transaction id
 * @param[in]  xconfig  RPC xml body
 * @param[out] cbret    Return xml tree, eg <rpc-reply>..., <rpc-error.. if retval = 0
 * @retval     1        OK
 * @retval     0        Fail, cbret set
 * @retval    -1        Error
 * @see device_send_generic_rpc
 */
static int
device_send_rpc_one(clixon_handle h,
                    device_handle dh,
                    uint64_t      tid,
                    cxobj        *xconfig,
                    cbuf         *cbret)
{
    int  retval = -1;

    clixon_debug(CLIXON_DBG_CTRL, "");
    if (device_send_generic_rpc(h, dh, xconfig) < 0)
        goto done;
    if (device_state_set(dh, CS_RPC_GENERIC) < 0)
        goto done;
    device_handle_tid_set(dh, tid);
    retval = 1;
 done:
    return retval;
}

/*! Apply rpc-template
 *
 * @param[in]  h       Clixon handle
 * @param[in]  xn      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, eg client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 * @see rpc_device_config_template_apply  Config template
 */
static int
rpc_device_rpc_template_apply(clixon_handle h,
                              cxobj        *xe,
                              cbuf         *cbret,
                              void         *arg,
                              void         *regarg)
{
    client_entry           *ce = (client_entry *)arg;
    int                     retval = -1;
    cxobj                  *xret = NULL;
    cvec                   *nsc = NULL;
    controller_transaction *ct = NULL;
    cbuf                   *cberr = NULL;
    cbuf                   *cbtr = NULL;
    int                     groups = 0;
    cvec                   *devvec = NULL;
    cg_var                 *cv;
    cxobj                  *xn;
    char                   *tmplname;
    cxobj                  *xinline;
    cxobj                  *xconfig = NULL;
    cxobj                  *xrpc;
    cxobj                  *xvars;
    cxobj                  *xvars0;
    cvec                   *cvv = NULL;
    cxobj                  *xv;
    char                   *varname;
    char                   *devname;
    char                   *pattern;
    device_handle           dh;
    int                     ix;
    int                     ret;

    clixon_debug(CLIXON_DBG_CTRL, "");
    /* Get template and device names.
     * XXX May destructively substitute xret in apply
     */
    if (xmldb_get0(h, "running", YB_MODULE, nsc, "devices", 1, WITHDEFAULTS_EXPLICIT, &xret, NULL, NULL) < 0)
        goto done;
    if ((tmplname = xml_find_body(xe, "template")) != NULL){
        if ((xconfig = xpath_first_name(xret, nsc, "devices/rpc-template", "name", tmplname, "/config")) == NULL){
            if (netconf_operation_failed(cbret, "application", "Template config not found")< 0)
                goto done;
            goto ok;
        }
        xvars0 = xpath_first_name(xret, nsc, "devices/rpc-template", "name", tmplname, "/variables");
    }
    else if ((xinline = xml_find_type(xe, NULL, "inline", CX_ELMNT)) != NULL) {
        if ((xconfig = xml_find_type(xinline, NULL, "config", CX_ELMNT)) == NULL) {
            if (netconf_operation_failed(cbret, "application", "Inline template config not found")< 0)
                goto done;
            goto ok;
        }
        xvars0 = xml_find_type(xinline, NULL, "variables", CX_ELMNT);
    }
    else{
        if (netconf_operation_failed(cbret, "application", "No template in rpc")< 0)
            goto done;
        goto ok;
    }
    if ((xn = xml_find(xe, "device")) != NULL)
        ;
    else if ((xn = xml_find(xe, "device-group")) != NULL)
        groups++;
    else {
        if (netconf_operation_failed(cbret, "application", "No device or device-group")< 0)
            goto done;
        goto ok;
    }
    pattern = xml_body(xn);
    xvars = xml_find_type(xe, NULL, "variables", CX_ELMNT);

    /* Match actual parameters in xvars with formal paremeters in xvars0 */
    ix = 0;
    while ((xv = xml_child_iter(xvars, &ix, CX_ELMNT)) != NULL) {
        varname = xml_find_body(xv, "name");
        if (xpath_first_name(xvars0, nsc, "variable", "name", varname, NULL) == NULL){
            if (netconf_unknown_element(cbret, "application", varname, "No such template variable")< 0)
                goto done;
            goto ok;
        }
    }
    ix = 0;
    while ((xv = xml_child_iter(xvars0, &ix, CX_ELMNT)) != NULL) {
        varname = xml_find_body(xv, "name");
        if (xpath_first_name(xvars, nsc, "variable", "name", varname, NULL) == NULL){
            if (clixon_xml_parse_va(YB_NONE, NULL, &xvars, NULL, "<variable><name>%s</name><value></value></variable>", varname) < 0)
                goto done;
        }
    }
    if (xvars2cvv(xvars, &cvv) < 0)
        goto done;
    /* Destructively substitute variables in xtempl
     * Maybe work on a copy instead?
     */
    if (cvv && xconfig){
        if (xml_apply(xconfig, -1, xml_template_apply, cvv) < 0)
            goto done;
        if (xml_sort_recurse(xconfig) < 0)
            goto done;
    }
    /* Initiate new transaction
     * Include the template name in the description so it shows up in
     * "show transactions" / "show transactions detail" instead of just
     * the generic "rpc-device template".
     * An inline template has no name, so use the name of the RPC element in
     * its config instead, e.g. "get-bgp-neighbor-information (inline)". The
     * RPC name comes first since "show transactions" truncates the description.
     */
    if ((cbtr = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    if (tmplname)
        cprintf(cbtr, "rpc-device template %s", tmplname);
    else {
        ix = 0;
        if ((xrpc = xml_child_iter(xconfig, &ix, CX_ELMNT)) != NULL)
            cprintf(cbtr, "%s (inline)", xml_name(xrpc));
        else
            cprintf(cbtr, "rpc-device template (inline)");
    }
    if ((ret = controller_transaction_new(h, ce, clicon_username_get(h), cbuf_get(cbtr), 0, &ct, &cberr)) < 0)
        goto done;
    if (ret == 0){
        if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cberr))< 0)
            goto done;
        goto ok;
    }
    if (devvec_create(h, pattern, xret, nsc, groups, &devvec) < 0)
        goto done;
    cv = NULL;
    while ((cv = cvec_each(devvec, cv)) != NULL){
        xn = cv_void_get(cv);
        if ((devname = xml_find_body(xn, "name")) == NULL)
            continue;
        if ((dh = device_handle_find(h, devname)) == NULL)
            continue;
        if (device_handle_conn_state_get(dh) != CS_OPEN)
            continue;
        if ((ret = device_dead_socket_check(dh, devname)) < 0)
            goto done;
        if (ret == 1)
            continue;
        if ((ret = device_send_rpc_one(h, dh, ct->ct_id, xconfig, cbret)) < 0)
            goto done;
        if (ret == 0)  /* Failed but cbret set */
            goto ok;
    }
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "<tid xmlns=\"%s\">%" PRIu64"</tid>", CONTROLLER_NAMESPACE, ct->ct_id);
    cprintf(cbret, "</rpc-reply>");

    /* No device started, close transaction */
    if (controller_transaction_nr_devices(h, ct->ct_id) == 0){ // XXX
        if (controller_transaction_failed(h, ct->ct_id, ct, NULL, TR_FAILED_DEV_IGNORE, "backend", "No device connected") < 0)
            goto done;
        if (controller_transaction_done(h, ct, TR_FAILED) < 0)
            goto done;
    }
 ok:
    retval = 0;
 done:
    if (cberr)
        cbuf_free(cberr);
    if (cbtr)
        cbuf_free(cbtr);
    if (cvv)
        cvec_free(cvv);
    if (xret)
        xml_free(xret);
    if (devvec)
        cvec_free(devvec);
    return retval;
}

/*! Apply device template callback, see clixon-controller.yang: devices/template/apply
 *
 * @param[in]  h       Clixon handle
 * @param[in]  xn      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, eg client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 * @see rpc_device_rpc_template_apply  RPC template
 */
int
rpc_device_template_apply(clixon_handle h,
                          cxobj        *xe,
                          cbuf         *cbret,
                          void         *arg,
                          void         *regarg)
{
    int   retval = -1;
    char *type;

    clixon_debug(CLIXON_DBG_CTRL, "");
    if ((type = xml_find_body(xe, "type")) == NULL){
        if (netconf_operation_failed(cbret, "application", "No type in rpc")< 0)
            goto done;
    }
    else if (strcmp(type, "CONFIG") == 0){
        if (rpc_device_config_template_apply(h, xe, cbret, arg, regarg) < 0)
            goto done;
    }
    else if (strcmp(type, "RPC") == 0){
        if (rpc_device_rpc_template_apply(h, xe, cbret, arg, regarg) < 0)
            goto done;
    }
    else {
        if (netconf_operation_failed(cbret, "application", "Invalid type in RPC")< 0)
            goto done;
    }
    retval = 0;
 done:
    return retval;
}

/*! Apply device template callback, see clixon-controller.yang: devices/template/apply
 *
 * @param[in]  h       Clixon handle
 * @param[in]  xn      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, eg client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 * @see rpc_device_rpc_template_apply  RPC template
 */
int
rpc_device_rpc(clixon_handle h,
               cxobj        *xe,
               cbuf         *cbret,
               void         *arg,
               void         *regarg)
{
    client_entry           *ce = (client_entry *)arg;
    int                     retval = -1;
    cxobj                  *xret = NULL;
    cvec                   *nsc = NULL;
    controller_transaction *ct = NULL;
    cbuf                   *cberr = NULL;
    int                     groups = 0;
    cvec                   *devvec = NULL;
    cg_var                 *cv;
    cxobj                  *xn;
    cxobj                  *xconfig = NULL;
    char                   *devname;
    char                   *pattern;
    device_handle           dh;
    int                     ret;

    clixon_debug(CLIXON_DBG_CTRL, "");
    /* Get device names */
    if (xmldb_get0(h, "running", YB_MODULE, nsc, "devices", 1, WITHDEFAULTS_EXPLICIT, &xret, NULL, NULL) < 0)
        goto done;
    if ((xn = xml_find(xe, "device")) != NULL)
        ;
    else if ((xn = xml_find(xe, "device-group")) != NULL)
        groups++;
    else {
        if (netconf_operation_failed(cbret, "application", "No device or device-group")< 0)
            goto done;
        goto ok;
    }
    pattern = xml_body(xn);

    if ((xconfig = xml_find_type(xe, NULL, "config", CX_ELMNT)) == NULL) {
        if (netconf_operation_failed(cbret, "application", "Inline template config not found")< 0)
            goto done;
        goto ok;
    }
    /* Initiate new transaction */
    if ((ret = controller_transaction_new(h, ce, clicon_username_get(h), "device-rpc", 0, &ct, &cberr)) < 0)
        goto done;
    if (ret == 0){
        if (netconf_operation_failed(cbret, "application", "%s", cbuf_get(cberr))< 0)
            goto done;
        goto ok;
    }
    if (devvec_create(h, pattern, xret, nsc, groups, &devvec) < 0)
        goto done;
    cv = NULL;
    while ((cv = cvec_each(devvec, cv)) != NULL){
        xn = cv_void_get(cv);
        if ((devname = xml_find_body(xn, "name")) == NULL)
            continue;
        if ((dh = device_handle_find(h, devname)) == NULL)
            continue;
        if (device_handle_conn_state_get(dh) != CS_OPEN)
            continue;
        if ((ret = device_dead_socket_check(dh, devname)) < 0)
            goto done;
        if (ret == 1)
            continue;
        if ((ret = device_send_rpc_one(h, dh, ct->ct_id, xconfig, cbret)) < 0)
            goto done;
        if (ret == 0)  /* Failed but cbret set */
            goto ok;
    }
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "<tid xmlns=\"%s\">%" PRIu64"</tid>", CONTROLLER_NAMESPACE, ct->ct_id);
    cprintf(cbret, "</rpc-reply>");

    /* No device started, close transaction */
    if (controller_transaction_nr_devices(h, ct->ct_id) == 0){
        if (controller_transaction_failed(h, ct->ct_id, ct, NULL, TR_FAILED_DEV_IGNORE, "backend", "No device connected") < 0)
            goto done;
        if (controller_transaction_done(h, ct, TR_FAILED) < 0)
            goto done;
    }
 ok:
    retval = 0;
 done:
    if (cberr)
        cbuf_free(cberr);
    if (xret)
        xml_free(xret);
    if (devvec)
        cvec_free(devvec);
    return retval;
}

/*! Read file contents into a cbuf
 *
 * @param[in]  filepath  Full path to file
 * @param[out] cb        Buffer with file contents
 * @retval     0         OK
 * @retval    -1         Error
 */
static int
file_read_cbuf(const char *filepath,
               cbuf       *cb)
{
    int   retval = -1;
    FILE *f = NULL;
    char  buf[4096];
    int   n;

    if ((f = fopen(filepath, "r")) == NULL){
        clixon_err(OE_UNIX, errno, "fopen(%s)", filepath);
        goto done;
    }
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0){
        if (cbuf_append_buf(cb, buf, n) < 0){
            clixon_err(OE_UNIX, errno, "cbuf_append_buf");
            goto done;
        }
    }
    if (ferror(f)){
        clixon_err(OE_UNIX, errno, "fread(%s)", filepath);
        goto done;
    }
    retval = 0;
 done:
    if (f)
        fclose(f);
    return retval;
}

/*! Get YANG schemas stored on the controller for a device
 *
 * If identifier is given, return that specific schema with content.
 * If no identifier, list all schemas in the device domain directory.
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, eg <rpc-reply>..., <rpc-error..
 * @param[in]  arg     Domain specific arg, ec client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
rpc_get_device_schema(clixon_handle h,
                      cxobj        *xe,
                      cbuf         *cbret,
                      void         *arg,
                      void         *regarg)
{
    int            retval = -1;
    char          *pattern;
    int            groups = 0;
    cvec          *devvec = NULL;
    cg_var        *cv;
    cvec          *nsc = NULL;
    cxobj         *xret = NULL;
    cxobj         *xn;
    cxobj         *xmnt;
    yang_stmt     *y;
    yang_stmt     *yspec;
    yang_stmt     *ymod;
    cbuf          *cb = NULL;
    char          *name;
    char          *revision;
    char          *modname;
    char          *modrev;
    char          *str;
    int            detail = 0;
    int            inext;
    const char    *filename;
    int            ret;

    if ((xn = xml_find(xe, "device")) != NULL)
        ;
    else if ((xn = xml_find(xe, "device-group")) != NULL)
        groups++;
    else{
        if (netconf_operation_failed(cbret, "application", "No device or device-group") < 0)
            goto done;
        goto ok;
    }
    pattern = xml_body(xn);
    name = xml_find_body(xe, "name");
    revision = xml_find_body(xe, "revision");
    if ((str = xml_find_body(xe, "detail")) != NULL)
        detail = strcmp(str, "true") == 0;
    /* Get running config to resolve devices */
    if ((ret = xmldb_get_cache(h, "running", &xret, NULL)) < 0)
        goto done;
    if (ret == 0){
        clixon_err(OE_DB, 0, "Error when reading from running_db");
        goto done;
    }
    if (devvec_create(h, pattern, xret, nsc, groups, &devvec) < 0)
        goto done;
    /* Use first matching device to resolve domain */
    cv = NULL;
    if ((cv = cvec_each(devvec, cv)) == NULL){
        if (netconf_operation_failed(cbret, "application", "No matching device found") < 0)
            goto done;
        goto ok;
    }
    if ((xn = cv_void_get(cv)) == NULL){
        if (netconf_operation_failed(cbret, "application", "No matching device found") < 0)
            goto done;
        goto ok;
    }
    if ((xmnt = xml_find_type(xn, NULL, "config", CX_ELMNT)) == NULL){
        if (netconf_operation_failed(cbret, "application", "No matching device mountpoint") < 0)
            goto done;
        goto ok;
    }
    if ((ret = xml_yang_mount_get(h, xmnt, NULL, NULL, &yspec)) < 0)
        goto done;
    if (ret == 0){
        if (netconf_operation_failed(cbret, "application", "No matching device YANG spec found") < 0)
            goto done;
        goto ok;
    }
    /* Build response */
    if ((cb = cbuf_new()) == NULL){
        clixon_err(OE_UNIX, errno, "cbuf_new");
        goto done;
    }
    inext = 0;
    while ((ymod = yn_iter(yspec, &inext)) != NULL) {
        modname = yang_argument_get(ymod);
        if (name != NULL && strcmp(name, modname) != 0)
            continue;
        modrev = NULL;
        if ((y = yang_find(ymod, Y_REVISION, NULL)) != NULL)
            modrev = yang_argument_get(y);
        if (modrev != NULL && revision != NULL && strcmp(revision, modrev) != 0)
            continue;
        cprintf(cb, "<schema xmlns=\"%s\">", CONTROLLER_NAMESPACE);
        cprintf(cb, "<name>%s</name>", modname);
        if (modrev)
            cprintf(cb, "<revision>%s</revision>", modrev);
        if ((y = yang_find(ymod, Y_NAMESPACE, NULL)) != NULL)
            cprintf(cb, "<namespace>%s</namespace>", yang_argument_get(y));
        if (detail){
            if ((filename = yang_filename_get(ymod)) == NULL)
                continue;
            cprintf(cb, "<data>");
            cprintf(cb, "<![CDATA[");
            if (file_read_cbuf(filename, cb) < 0)
                goto done;
            cprintf(cb, "]]>");
            cprintf(cb, "</data>");
        }
        cprintf(cb, "</schema>");
    }
    cprintf(cbret, "<rpc-reply xmlns=\"%s\">", NETCONF_BASE_NAMESPACE);
    cprintf(cbret, "%s", cbuf_get(cb));
    cprintf(cbret, "</rpc-reply>");
 ok:
    retval = 0;
 done:
    if (cb)
        cbuf_free(cb);
    if (devvec)
        cvec_free(devvec);
    return retval;
}

/*! Send current progress of ongoing transactions to a new progress subscriber
 *
 * A client can subscribe to the controller-transaction-progress stream after a transaction
 * has started
 * @param[in]  h       Clixon handle
 * @param[in]  xe      Request: <rpc><xn></rpc>
 * @param[out] cbret   Return xml tree, not written
 * @param[in]  arg     Domain specific arg, ec client-entry or FCGX_Request
 * @param[in]  regarg  User argument given at rpc_callback_register()
 * @retval     0       OK
 * @retval    -1       Error
 */
static int
rpc_create_subscription_progress(clixon_handle h,
                                 cxobj        *xe,
                                 cbuf         *cbret,
                                 void         *arg,
                                 void         *regarg)
{
    int                     retval = -1;
    controller_transaction *ct = NULL;
    char                   *stream;

    if ((stream = xml_find_body(xe, "stream")) == NULL ||
        strcmp(stream, "controller-transaction-progress") != 0)
        goto ok;
    while ((ct = controller_transaction_each(h, ct)) != NULL){
        if (ct->ct_state == TS_DONE)
            continue;
        if (controller_transaction_progress_notify(h, ct) < 0)
            goto done;
    }
 ok:
    retval = 0;
 done:
    return retval;
}

/*! Register callback for rpc calls
 */
int
controller_rpc_init(clixon_handle h)
{
    int retval = -1;

    /* Must be registered before core create-subscription handler, see callback */
    if (rpc_callback_register(h, rpc_create_subscription_progress,
                              NULL,
                              EVENT_RFC5277_NAMESPACE,
                              "create-subscription"
                              ) < 0)
        goto done;

    if (rpc_callback_register(h, rpc_config_pull,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "config-pull"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_controller_commit,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "controller-commit"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_connection_change,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "connection-change"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_get_device_config,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "get-device-config"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_transaction_error,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "transaction-error"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_transactions_actions_done,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "transaction-actions-done"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_device_rpc_result,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "device-rpc-result"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_datastore_diff,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "datastore-diff"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_device_template_apply,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "device-template-apply"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_device_rpc,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "device-rpc"
                              ) < 0)
        goto done;
    if (rpc_callback_register(h, rpc_get_device_schema,
                              NULL,
                              CONTROLLER_NAMESPACE,
                              "get-device-schema"
                              ) < 0)
        goto done;
    retval = 0;
 done:
    return retval;
}
