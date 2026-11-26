/*
 *  Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 2 as
 *  published by the Free Software Foundation.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 */

/* The ConnMan watch against a fake ConnMan on a private bus */

#include "cm_dbus.h"

#include <ofono/log.h>

#include <gio/gio.h>
#include <string.h>

#define WAIT_MS 5000
#define QUIET_MS 200

void
ofono_debug(
    const char* format,
    ...)
{
}

/*==========================================================================*
 * Fake ConnMan
 *==========================================================================*/

typedef struct fake_service {
    const char* path;
    const char* iface;
    const char* state;
    const char* addr;
    const char* netmask;
    const char* gateway;
    const char* const* dns;
} FakeService;

static const char* const test_dns[] = { "192.168.1.1", "fd00::1", NULL };

static GTestDBus* test_bus;
static GDBusConnection* cm_conn;    /* ConnMan's connection */
static GDBusConnection* other_conn; /* someone else's */
static guint cm_object;
static guint cm_name;
static FakeService cm_services[4];
static guint cm_count;
static int cm_queries;
static gboolean cm_hold;            /* keep the answers back */
static GPtrArray* cm_held;

static const char cm_xml[] =
    "<node><interface name='net.connman.Manager'>"
    "<method name='GetServices'>"
    "<arg type='a(oa{sv})' direction='out'/></method>"
    "</interface></node>";

static
GVariant*
fake_service_props(
    const FakeService* s)
{
    GVariantBuilder props, ethernet, ipv4;

    g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&props, "{sv}", "Type",
        g_variant_new_string("wifi"));
    g_variant_builder_add(&props, "{sv}", "State",
        g_variant_new_string(s->state));
    g_variant_builder_add(&props, "{sv}", "Strength",
        g_variant_new_byte(70));

    g_variant_builder_init(&ethernet, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&ethernet, "{sv}", "Method",
        g_variant_new_string("auto"));
    g_variant_builder_add(&ethernet, "{sv}", "Interface",
        g_variant_new_string(s->iface));
    g_variant_builder_add(&props, "{sv}", "Ethernet",
        g_variant_builder_end(&ethernet));

    g_variant_builder_init(&ipv4, G_VARIANT_TYPE_VARDICT);
    if (s->addr) {
        g_variant_builder_add(&ipv4, "{sv}", "Method",
            g_variant_new_string("dhcp"));
        g_variant_builder_add(&ipv4, "{sv}", "Address",
            g_variant_new_string(s->addr));
        g_variant_builder_add(&ipv4, "{sv}", "Netmask",
            g_variant_new_string(s->netmask));
        if (s->gateway) {
            g_variant_builder_add(&ipv4, "{sv}", "Gateway",
                g_variant_new_string(s->gateway));
        }
    }
    g_variant_builder_add(&props, "{sv}", "IPv4",
        g_variant_builder_end(&ipv4));
    g_variant_builder_add(&props, "{sv}", "Nameservers",
        g_variant_new_strv(s->dns ? (const char**)s->dns : NULL,
            s->dns ? -1 : 0));
    return g_variant_builder_end(&props);
}

static
void
cm_reply(
    GDBusMethodInvocation* call)
{
    GVariantBuilder services;
    guint i;

    g_variant_builder_init(&services, G_VARIANT_TYPE("a(oa{sv})"));
    for (i = 0; i < cm_count; i++) {
        g_variant_builder_add(&services, "(o@a{sv})", cm_services[i].path,
            fake_service_props(cm_services + i));
    }
    g_dbus_method_invocation_return_value(call,
        g_variant_new("(a(oa{sv}))", &services));
}

static
void
cm_method_call(
    GDBusConnection* conn,
    const char* sender,
    const char* path,
    const char* iface,
    const char* method,
    GVariant* params,
    GDBusMethodInvocation* call,
    gpointer user_data)
{
    cm_queries++;
    if (cm_hold) {
        g_ptr_array_add(cm_held, call);
    } else {
        cm_reply(call);
    }
}

/* Answers the i-th question kept back, with the services as they are now */
static
void
cm_reply_held(
    guint i)
{
    g_assert_cmpuint(i, < ,cm_held->len);
    g_assert(cm_held->pdata[i]);
    cm_reply(cm_held->pdata[i]);
    cm_held->pdata[i] = NULL;
}

static const GDBusInterfaceVTable cm_vtable = { cm_method_call };

static
void
cm_start(void)
{
    GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(cm_xml, NULL);

    g_assert(info);
    cm_object = g_dbus_connection_register_object(cm_conn, "/",
        info->interfaces[0], &cm_vtable, NULL, NULL, NULL);
    g_assert(cm_object);
    g_dbus_node_info_unref(info);
    cm_name = g_bus_own_name_on_connection(cm_conn, "net.connman",
        G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
}

static
void
cm_stop(void)
{
    g_bus_unown_name(cm_name);
    g_dbus_connection_unregister_object(cm_conn, cm_object);
    cm_name = cm_object = 0;
}

static
void
cm_signal(
    GDBusConnection* conn,
    const char* path,
    const char* iface,
    const char* name,
    GVariant* args)
{
    g_assert(g_dbus_connection_emit_signal(conn, NULL, path, iface, name,
        args, NULL));
}

static
void
cm_services_changed(
    GDBusConnection* conn)
{
    /* The watch asks again whatever it says */
    cm_signal(conn, "/", "net.connman.Manager", "ServicesChanged",
        g_variant_new("(@a(oa{sv})@ao)",
            g_variant_new_array(G_VARIANT_TYPE("(oa{sv})"), NULL, 0),
            g_variant_new_objv(NULL, 0)));
}

static
void
cm_property_changed(
    GDBusConnection* conn,
    const char* path,
    const char* name,
    GVariant* value)
{
    cm_signal(conn, path, "net.connman.Service", "PropertyChanged",
        g_variant_new("(sv)", name, value));
}

static
FakeService*
cm_add(
    const char* path,
    const char* iface,
    const char* state,
    const char* addr)
{
    FakeService* s = cm_services + cm_count++;

    g_assert_cmpuint(cm_count, <= ,G_N_ELEMENTS(cm_services));
    memset(s, 0, sizeof(*s));
    s->path = path;
    s->iface = iface;
    s->state = state;
    s->addr = addr;
    s->netmask = "255.255.255.0";
    s->gateway = "192.168.1.1";
    s->dns = test_dns;
    return s;
}

/*==========================================================================*
 * What the watch reports
 *==========================================================================*/

static int calls;
static char* last_addr;
static guint32 last_prefix;
static char* last_gateway;
static guint32 last_dns_count;
static char* last_dns;

static
void
on_address(
    const char* addr,
    guint32 prefix,
    const char* gateway,
    guint32 dns_count,
    const char* dns,
    void* user_data)
{
    g_assert(user_data == &calls);
    calls++;
    g_free(last_addr);
    g_free(last_gateway);
    g_free(last_dns);
    last_addr = g_strdup(addr);
    last_prefix = prefix;
    last_gateway = g_strdup(gateway);
    last_dns_count = dns_count;
    last_dns = g_strdup(dns);
}

static
gboolean
timed_out(
    gpointer data)
{
    *(gboolean*)data = TRUE;
    return G_SOURCE_REMOVE;
}

/* Runs the loop until there have been that many calls */
static
void
wait_calls(
    int n)
{
    gboolean timeout = FALSE;
    const guint id = g_timeout_add(WAIT_MS, timed_out, &timeout);

    while (calls < n && !timeout) {
        g_main_context_iteration(NULL, TRUE);
    }
    if (!timeout) {
        g_source_remove(id);
    }
    g_assert_cmpint(calls, == ,n);
}

/* Runs the loop for a while, for what must not happen */
/* Runs the loop until ConnMan has been asked that many times in all */
static
void
wait_queries(
    int n)
{
    gboolean timeout = FALSE;
    const guint id = g_timeout_add(WAIT_MS, timed_out, &timeout);

    while (cm_queries < n && !timeout) {
        g_main_context_iteration(NULL, TRUE);
    }
    if (!timeout) {
        g_source_remove(id);
    }
    g_assert_cmpint(cm_queries, == ,n);
}

static
void
run_quiet(void)
{
    gboolean timeout = FALSE;

    g_timeout_add(QUIET_MS, timed_out, &timeout);
    while (!timeout) {
        g_main_context_iteration(NULL, TRUE);
    }
}

static
CmWatch*
setup(void)
{
    CmWatch* watch;

    calls = 0;
    cm_count = 0;
    cm_queries = 0;
    cm_hold = FALSE;
    g_ptr_array_set_size(cm_held, 0);
    watch = cm_watch_new("wlan0", on_address, &calls);
    g_assert(watch);
    return watch;
}

static
void
teardown(
    CmWatch* watch)
{
    cm_watch_free(watch);
    if (cm_name) {
        cm_stop();
    }
    /* Nothing after it's gone */
    run_quiet();
    g_clear_pointer(&last_addr, g_free);
    g_clear_pointer(&last_gateway, g_free);
    g_clear_pointer(&last_dns, g_free);
}

/*==========================================================================*
 * Tests
 *==========================================================================*/

static
void
test_connman_starts_later(void)
{
    CmWatch* watch = setup();

    run_quiet();
    g_assert_cmpint(calls, == ,0);

    cm_add("/net/connman/service/wifi_home", "wlan0", "online",
        "192.168.1.244");
    cm_start();
    wait_calls(1);
    g_assert_cmpstr(last_addr, == ,"192.168.1.244");
    g_assert_cmpuint(last_prefix, == ,24);
    g_assert_cmpstr(last_gateway, == ,"192.168.1.1");
    /* The IPv6 server is not for the modem */
    g_assert_cmpstr(last_dns, == ,"192.168.1.1");
    g_assert_cmpuint(last_dns_count, == ,1);
    teardown(watch);
}

static
void
test_only_our_interface_connected(void)
{
    CmWatch* watch = setup();
    FakeService* wifi;

    cm_add("/net/connman/service/ethernet", "eth0", "online", "10.0.0.2");
    wifi = cm_add("/net/connman/service/wifi_home", "wlan0", "association",
        NULL);
    cm_start();
    run_quiet();
    g_assert_cmpint(cm_queries, == ,1);
    g_assert_cmpint(calls, == ,0);

    /* Associated, but no address yet */
    wifi->state = "configuration";
    cm_property_changed(cm_conn, wifi->path, "State",
        g_variant_new_string(wifi->state));
    run_quiet();
    g_assert_cmpint(cm_queries, == ,2);
    g_assert_cmpint(calls, == ,0);

    wifi->state = "ready";
    wifi->addr = "192.168.1.244";
    cm_property_changed(cm_conn, wifi->path, "State",
        g_variant_new_string(wifi->state));
    wait_calls(1);
    g_assert_cmpstr(last_addr, == ,"192.168.1.244");
    teardown(watch);
}

static
void
test_changes(void)
{
    CmWatch* watch = setup();
    FakeService* wifi = cm_add("/net/connman/service/wifi_home", "wlan0",
        "online", "192.168.1.244");
    int queries;

    cm_start();
    wait_calls(1);

    /* A new lease */
    wifi->addr = "192.168.1.50";
    wifi->netmask = "255.255.0.0";
    cm_property_changed(cm_conn, wifi->path, "IPv4",
        g_variant_new_string("whatever"));
    wait_calls(2);
    g_assert_cmpstr(last_addr, == ,"192.168.1.50");
    g_assert_cmpuint(last_prefix, == ,16);

    /* No gateway */
    wifi->gateway = NULL;
    cm_services_changed(cm_conn);
    wait_calls(3);
    g_assert_null(last_gateway);

    /* Nothing new, nothing said */
    cm_services_changed(cm_conn);
    run_quiet();
    g_assert_cmpint(calls, == ,3);

    /* The signal strength isn't even asked about */
    queries = cm_queries;
    cm_property_changed(cm_conn, wifi->path, "Strength",
        g_variant_new_byte(40));
    run_quiet();
    g_assert_cmpint(cm_queries, == ,queries);
    teardown(watch);
}

static
void
test_disconnect(void)
{
    CmWatch* watch = setup();
    FakeService* wifi = cm_add("/net/connman/service/wifi_home", "wlan0",
        "online", "192.168.1.244");

    cm_start();
    wait_calls(1);

    /* Disconnecting, the address still listed: not to be used */
    wifi->state = "disconnect";
    cm_property_changed(cm_conn, wifi->path, "State",
        g_variant_new_string(wifi->state));
    wait_calls(2);
    g_assert_null(last_addr);
    g_assert_cmpuint(last_prefix, == ,0);
    g_assert_null(last_gateway);
    g_assert_cmpuint(last_dns_count, == ,0);

    /* Gone from the list altogether: still nothing to say */
    wifi->state = "idle";
    wifi->addr = NULL;
    cm_count = 0;
    cm_services_changed(cm_conn);
    run_quiet();
    g_assert_cmpint(calls, == ,2);
    teardown(watch);
}

static
void
test_connman_restarts(void)
{
    CmWatch* watch = setup();

    cm_add("/net/connman/service/wifi_home", "wlan0", "online",
        "192.168.1.244");
    cm_start();
    wait_calls(1);

    cm_stop();
    wait_calls(2);
    g_assert_null(last_addr);

    cm_start();
    wait_calls(3);
    g_assert_cmpstr(last_addr, == ,"192.168.1.244");
    teardown(watch);
}

static
void
test_others_ignored(void)
{
    CmWatch* watch = setup();
    FakeService* wifi = cm_add("/net/connman/service/wifi_home", "wlan0",
        "online", "192.168.1.244");

    cm_start();
    wait_calls(1);

    /* Anyone can send these; only ConnMan's count */
    cm_services_changed(other_conn);
    cm_property_changed(other_conn, wifi->path, "State",
        g_variant_new_string("idle"));
    run_quiet();
    g_assert_cmpint(cm_queries, == ,1);
    g_assert_cmpint(calls, == ,1);
    teardown(watch);
}

static
void
test_stale_reply(void)
{
    CmWatch* watch = setup();
    FakeService* wifi = cm_add("/net/connman/service/wifi_home", "wlan0",
        "online", "192.168.1.244");

    cm_start();
    wait_calls(1);

    /* Asked twice; the first answer, when it comes, is out of date */
    cm_hold = TRUE;
    cm_services_changed(cm_conn);
    wait_queries(2);
    cm_services_changed(cm_conn);
    wait_queries(3);

    /* The first question's answer is not passed on... */
    wifi->addr = "192.168.1.50";
    cm_reply_held(0);
    run_quiet();
    g_assert_cmpint(calls, == ,1);

    /* ...the second one's is */
    wifi->addr = "192.168.1.99";
    cm_reply_held(1);
    wait_calls(2);
    run_quiet();
    g_assert_cmpint(calls, == ,2);
    g_assert_cmpstr(last_addr, == ,"192.168.1.99");
    teardown(watch);
}

static
void
test_free_while_asking(void)
{
    CmWatch* watch = setup();

    cm_add("/net/connman/service/wifi_home", "wlan0", "online",
        "192.168.1.50");
    cm_start();
    wait_calls(1);

    /*
     * Asked twice, the first answer in: the answer to the second comes to
     * a watch that's gone.
     */
    cm_hold = TRUE;
    cm_services_changed(cm_conn);
    wait_queries(2);
    cm_services_changed(cm_conn);
    wait_queries(3);
    cm_reply_held(0);
    run_quiet();
    cm_watch_free(watch);
    cm_reply_held(1);

    /* teardown() waits for it */
    teardown(NULL);
    g_assert_cmpint(calls, == ,1);
}

int
main(
    int argc,
    char* argv[])
{
    const char* address;
    int ret;

    g_test_init(&argc, &argv, NULL);

    /* The watch is on the system bus: make that a private one */
    test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test_bus);
    address = g_test_dbus_get_bus_address(test_bus);
    g_setenv("DBUS_SYSTEM_BUS_ADDRESS", address, TRUE);
    cm_conn = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
    other_conn = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
    g_assert(cm_conn && other_conn);
    cm_held = g_ptr_array_new();

    g_test_add_func("/cm_dbus/connman_starts_later",
        test_connman_starts_later);
    g_test_add_func("/cm_dbus/only_our_interface_connected",
        test_only_our_interface_connected);
    g_test_add_func("/cm_dbus/changes", test_changes);
    g_test_add_func("/cm_dbus/disconnect", test_disconnect);
    g_test_add_func("/cm_dbus/connman_restarts", test_connman_restarts);
    g_test_add_func("/cm_dbus/others_ignored", test_others_ignored);
    g_test_add_func("/cm_dbus/stale_reply", test_stale_reply);
    g_test_add_func("/cm_dbus/free_while_asking", test_free_while_asking);
    ret = g_test_run();

    g_ptr_array_free(cm_held, TRUE);

    g_object_unref(cm_conn);
    g_object_unref(other_conn);
    g_test_dbus_down(test_bus);
    g_object_unref(test_bus);
    return ret;
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
