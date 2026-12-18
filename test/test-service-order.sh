#!/usr/bin/env bash
# Re-applying an unchanged service must not move its entries in an ordered-by user list
#
# A service creates two adjacent entries in an ordered-by user list (openconfig system dns
# servers), between two entries that are not owned by any service:
#   1.1.1.1 (manual), 2.2.2.2 2.2.2.3 (service dns-server s1), 3.3.3.3 (manual)
# Re-applying s1 strips its entries from the actions db, and the service writes them back
# unchanged. Expected:
# - The order stays 1.1.1.1 2.2.2.2 2.2.2.3 3.3.3.3, in the controller and on the devices
# - Nothing is pushed, so an unrelated, unpulled change on a device does not make the
#   re-apply fail with "Device X has changed config"
# When s1 no longer creates 2.2.2.2, 2.2.2.3 moves up into its place: 1.1.1.1 2.2.2.3 3.3.3.3

# Magic line must be first in script (see README.md)
s="$_" ; . ./lib.sh || if [ "$s" = $0 ]; then exit 0; else return 0; fi

: ${check:=false}

# Reset devices with initial config
(. ./reset-devices.sh)

dir=/var/tmp/$0
modules=$dir/modules
fyang=$dir/dns-order.yang
CFG=$dir/controller.xml
CFD=$dir/conf.d
test -d $dir || mkdir -p $dir
test -d $modules || mkdir -p $modules
test -d $CFD || mkdir -p $CFD
pycode=$modules/dns-order.py

cat <<EOF > $CFG
<clixon-config xmlns="http://clicon.org/config">
  <CLICON_FEATURE>ietf-netconf:startup</CLICON_FEATURE> <!-- Controller requires startup -->
  <CLICON_CONFIGFILE>$CFG</CLICON_CONFIGFILE>
  <CLICON_CONFIGDIR>$CFD</CLICON_CONFIGDIR>
  <CLICON_CONFIG_EXTEND>clixon-controller-config</CLICON_CONFIG_EXTEND>
  <CLICON_YANG_DIR>${DATADIR}/clixon</CLICON_YANG_DIR>
  <CLICON_YANG_DIR>${DATADIR}/controller/common</CLICON_YANG_DIR>
  <CLICON_YANG_DIR>${DATADIR}/controller/main</CLICON_YANG_DIR>
  <CLICON_YANG_MAIN_DIR>$dir</CLICON_YANG_MAIN_DIR>
  <CLICON_YANG_DOMAIN_DIR>$dir</CLICON_YANG_DOMAIN_DIR>
  <CLICON_YANG_SCHEMA_MOUNT>true</CLICON_YANG_SCHEMA_MOUNT>
  <CLICON_YANG_USE_ORIGINAL>true</CLICON_YANG_USE_ORIGINAL>
  <CLICON_BACKEND_DIR>${LIBDIR}/controller/backend</CLICON_BACKEND_DIR>
  <CLICON_BACKEND_USER>${CLICON_USER}</CLICON_BACKEND_USER>
  <CLICON_BACKEND_PRIVILEGES>none</CLICON_BACKEND_PRIVILEGES>
  <CLICON_BACKEND_PIDFILE>${LOCALSTATEDIR}/run/controller.pid</CLICON_BACKEND_PIDFILE>
  <CLICON_CLI_DIR>${LIBDIR}/controller/cli</CLICON_CLI_DIR>
  <CLICON_CLISPEC_DIR>${LIBDIR}/controller/clispec</CLICON_CLISPEC_DIR>
  <CLICON_AUTOCLI_CACHE_DIR>${LIBDIR}/controller/autocli</CLICON_AUTOCLI_CACHE_DIR>
  <CLICON_CLI_MODE>operation</CLICON_CLI_MODE>
  <CLICON_CLI_HELPSTRING_TRUNCATE>true</CLICON_CLI_HELPSTRING_TRUNCATE>
  <CLICON_CLI_HELPSTRING_LINES>1</CLICON_CLI_HELPSTRING_LINES>
  <CLICON_CLI_OUTPUT_FORMAT>text</CLICON_CLI_OUTPUT_FORMAT>
  <CLICON_SOCK>${LOCALSTATEDIR}/run/controller.sock</CLICON_SOCK>
  <CLICON_SOCK_GROUP>${CLICON_GROUP}</CLICON_SOCK_GROUP>
  <CLICON_SOCK_PRIO>true</CLICON_SOCK_PRIO>
  <CLICON_XMLDB_DIR>$dir</CLICON_XMLDB_DIR>
  <CLICON_XMLDB_MULTI>true</CLICON_XMLDB_MULTI>
  <CLICON_STARTUP_MODE>init</CLICON_STARTUP_MODE>
  <CLICON_STREAM_DISCOVERY_RFC5277>true</CLICON_STREAM_DISCOVERY_RFC5277>
  <!-- Cant split config file since pyapi cant read that -->
  <CONTROLLER_ACTION_COMMAND xmlns="http://clicon.org/controller-config">${BINDIR}/clixon_server.py -f $CFG</CONTROLLER_ACTION_COMMAND>
  <CONTROLLER_PYAPI_MODULE_PATH xmlns="http://clicon.org/controller-config">$modules</CONTROLLER_PYAPI_MODULE_PATH>
  <CONTROLLER_PYAPI_MODULE_FILTER xmlns="http://clicon.org/controller-config"></CONTROLLER_PYAPI_MODULE_FILTER>
  <CONTROLLER_PYAPI_PIDFILE xmlns="http://clicon.org/controller-config">/tmp/clixon_pyapi.pid</CONTROLLER_PYAPI_PIDFILE>  <!-- clicon goup cannot write in ${LOCALSTATEDIR} -->
</clixon-config>
EOF

cp ../src/autocli.xml $CFD/

cat <<EOF > $fyang
module dns-order {
    namespace "http://clicon.org/dns-order";
    prefix dns-order;

    import clixon-controller { prefix ctrl; }
    revision 2026-12-16{
        description "Test service creating an entry in an ordered-by user list";
    }
    augment "/ctrl:services" {
        list dns-server {
            key service-name;
            leaf service-name {
                type string;
            }
            description "Creates DNS servers on every device";
            leaf-list address {
                type string;
            }
            uses ctrl:created-by-service;
        }
    }
}
EOF

cat <<EOF > $pycode
from clixon.parser import parse_template

SERVICE = "dns-server"

SERVER_XML = """
<server cl:creator="dns-server[service-name='{{SERVICE_NAME}}']" nc:operation="merge" xmlns:cl="http://clicon.org/lib">
    <address>{{ADDRESS}}</address>
    <config>
        <address>{{ADDRESS}}</address>
    </config>
</server>
"""

def setup(root, log, **kwargs):
    try:
        _ = root.services
    except Exception:
        return

    for instance in root.services.dns_server:
        if instance.service_name != kwargs["instance"]:
            continue
        for device in root.devices.device:
            system = device.config.system
            if system.get_elements("dns") == []:
                system.create("dns")
            if system.dns.get_elements("servers") == []:
                system.dns.create("servers")
            for address in instance.get_elements("address"):
                server = parse_template(SERVER_XML,
                                        SERVICE_NAME=instance.service_name.cdata,
                                        ADDRESS=address.cdata).server
                system.dns.servers.add(server)

if __name__ == "__main__":
    setup()
EOF

# Order of DNS servers of a device in the controller's running config, eg "1.1.1.1 2.2.2.2 3.3.3.3"
function controller_order()
{
    local name=$1

    ${clixon_netconf} -q0 -f $CFG <<EOF | tr -d ' \n' | grep -o "<server><address>[^<]*" | sed 's/.*>//' | tr '\n' ' ' | sed 's/ $//'
<rpc xmlns="urn:ietf:params:xml:ns:netconf:base:1.0" message-id="42">
  <get-config>
    <source><running/></source>
    <filter type="xpath" select="/ctrl:devices/ctrl:device[ctrl:name='$name']/ctrl:config/oc-sys:system/oc-sys:dns" xmlns:ctrl="http://clicon.org/controller" xmlns:oc-sys="http://openconfig.net/yang/system"/>
  </get-config>
</rpc>]]>]]>
EOF
}

# Order of DNS servers on the device itself
function device_order()
{
    local ip=$1

    ssh ${SSHID} -l $USER $ip clixon_cli -1 show configuration cli | grep "system dns servers server " | awk '{print $5}' | uniq | tr '\n' ' ' | sed 's/ $//'
}

# Check DNS server order on all devices, in the controller and on the device
function check_order()
{
    local expect=$1
    local i=1

    for ip in $CONTAINERS; do
        NAME=$IMG$i
        new "Controller order on $NAME: $expect"
        order=$(controller_order $NAME)
        if [ "$order" != "$expect" ]; then
            err "$expect" "$order"
        fi
        new "Device order on $NAME: $expect"
        order=$(device_order $ip)
        if [ "$order" != "$expect" ]; then
            err "$expect" "$order"
        fi
        i=$((i+1))
    done
}

if $BE; then
    new "Kill old backend"
    stop_backend -f $CFG

    new "Start new backend -s init -f $CFG"
    start_backend -s init -f $CFG
fi

new "Wait backend"
wait_backend

# Reset controller
new "reset controller"
(. ./reset-controller.sh)

new "Close all devices"
expectpart "$($clixon_cli -1 -f $CFG connection close)" 0 ""

new "Connect to devices"
expectpart "$($clixon_cli -1 -f $CFG connection open)" 0 ""

new "Sleep and verify devices are open"
sleep_open "$CFD" ""

new "Verify service processes are running"
expectpart "$($clixon_cli -1 -f $CFG processes service status)" 0 ".*running.*" ""

# 1.1.1.1 manual, 2.2.2.2 and 2.2.2.3 from service s1, 3.3.3.3 manual, in that order
for i in $(seq 1 $nr); do
    new "Add manual DNS server 1.1.1.1 on $IMG$i"
    expectpart "$($clixon_cli -1 -f $CFG -m configure set devices device $IMG$i config system dns servers server 1.1.1.1 config address 1.1.1.1)" 0 ""
done

new "Commit 1.1.1.1"
expectpart "$($clixon_cli -1 -f $CFG -m configure commit 2>&1)" 0 "^$"

new "Add service dns-server s1 with 2.2.2.2 and 2.2.2.3"
expectpart "$($clixon_cli -1 -f $CFG -m configure set services dns-server s1 address 2.2.2.2)" 0 ""
expectpart "$($clixon_cli -1 -f $CFG -m configure set services dns-server s1 address 2.2.2.3)" 0 ""

new "Commit service s1"
expectpart "$($clixon_cli -1 -f $CFG -m configure commit 2>&1)" 0 "^$"

for i in $(seq 1 $nr); do
    new "Add manual DNS server 3.3.3.3 on $IMG$i"
    expectpart "$($clixon_cli -1 -f $CFG -m configure set devices device $IMG$i config system dns servers server 3.3.3.3 config address 3.3.3.3)" 0 ""
done

new "Commit 3.3.3.3"
expectpart "$($clixon_cli -1 -f $CFG -m configure commit 2>&1)" 0 "^$"

check_order "1.1.1.1 2.2.2.2 2.2.2.3 3.3.3.3"

# Re-apply the unchanged service
new "Re-apply s1 diff: no change"
expectpart "$($clixon_cli -1 -f $CFG -m configure apply services dns-order:dns-server s1 diff 2>&1)" 0 --not-- "${IMG}1" "${IMG}2" "address"

new "Re-apply s1"
expectpart "$($clixon_cli -1 -f $CFG -m configure apply services dns-order:dns-server s1 2>&1)" 0 "^$"

# Fails if the re-created entries were appended to the end of the list
check_order "1.1.1.1 2.2.2.2 2.2.2.3 3.3.3.3"

# s1 no longer creates 2.2.2.2: 2.2.2.3 must take its place
new "Remove 2.2.2.2 from s1"
expectpart "$($clixon_cli -1 -f $CFG -m configure delete services dns-server s1 address 2.2.2.2)" 0 ""

new "Commit s1 without 2.2.2.2"
expectpart "$($clixon_cli -1 -f $CFG -m configure commit 2>&1)" 0 "^$"

check_order "1.1.1.1 2.2.2.3 3.3.3.3"

# Change something unrelated directly on the first device, without pulling
ip1=$(echo $CONTAINERS | awk '{print $1}')
new "Change login-banner directly on ${IMG}1"
ret=$(ssh $ip1 ${SSHID} -l ${USER} -o StrictHostKeyChecking=no -o PasswordAuthentication=no -s netconf <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<hello xmlns="urn:ietf:params:xml:ns:netconf:base:1.0">
   <capabilities>
      <capability>urn:ietf:params:netconf:base:1.0</capability>
   </capabilities>
</hello>]]>]]>
<rpc xmlns="urn:ietf:params:xml:ns:netconf:base:1.0" message-id="42">
  <edit-config>
    <target><candidate/></target>
    <config>
      <system xmlns="http://openconfig.net/yang/system">
        <config>
          <login-banner>changed on device</login-banner>
        </config>
      </system>
    </config>
  </edit-config>
</rpc>]]>]]>
<rpc xmlns="urn:ietf:params:xml:ns:netconf:base:1.0" message-id="43"><commit/></rpc>]]>]]>
EOF
    )
match=$(echo $ret | grep --null -Eo "<rpc-error>") || true
if [ -n "$match" ]; then
    err1 "netconf rpc-error detected" "$ret"
fi

# The re-apply changes nothing on ${IMG}1, so it must not be pushed or checked
new "Re-apply s1 with ${IMG}1 changed on device"
expectpart "$($clixon_cli -1 -f $CFG -m configure apply services dns-order:dns-server s1 2>&1)" 0 "^$" --not-- "has changed config"

check_order "1.1.1.1 2.2.2.3 3.3.3.3"

if $BE; then
    new "Kill old backend"
    stop_backend -f $CFG
fi

sudo rm -rf $dir

endtest
