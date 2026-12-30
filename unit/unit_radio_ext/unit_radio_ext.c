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

/*
 * What mtk_radio_ext.c puts into a transaction, through each of the
 * interface tables: the code, the serial, the arguments and, over AIDL,
 * the client id that ends them. The expected codes and layouts are the
 * ones of MediaTek's own client (MwiRIL) and are written out here.
 */

#include "mtk_radio_ext.h"
#include "mtk_radio_ext_priv.h"
#include "mtk_radio_ext_iface.h"
#include "mtk_radio_ext_types.h"
#include "binder_util.h"
#include "dbus_ext.h"
#include "mtk_util.h"

#include <ofono/log.h>
#include <ofono/misc.h>

#include <gbinder.h>

#include <string.h>

/* G_DEFINE_TYPE's, which no header declares */
GType mtk_radio_ext_get_type(void);

/*==========================================================================*
 * The transaction that was made
 *==========================================================================*/

typedef struct test_arg {
    char type;      /* 'i' int32, 's' string */
    gint32 i;
    char* s;
} TestArg;

static GArray* test_args;
static GSList* test_allocs;
static GBinderClient* test_client;      /* the one the request was made on */
static gint32 test_req_code;
static gint32 test_tx_code;
static guint test_tx_count;
static int test_request;                /* its address is the request */

/* Addresses to tell the clients apart, never looked into */
static int test_ims_client, test_voice_client;
#define IMS_CLIENT ((GBinderClient*)&test_ims_client)
#define VOICE_CLIENT ((GBinderClient*)&test_voice_client)

static
void
test_args_reset(void)
{
    guint i;

    if (test_args) {
        for (i = 0; i < test_args->len; i++) {
            g_free(g_array_index(test_args, TestArg, i).s);
        }
        g_array_free(test_args, TRUE);
    }
    test_args = g_array_new(FALSE, TRUE, sizeof(TestArg));
    g_slist_free_full(test_allocs, g_free);
    test_allocs = NULL;
    test_client = NULL;
    test_req_code = test_tx_code = -1;
    test_tx_count = 0;
}

static
void
test_args_free(void)
{
    test_args_reset();
    g_array_free(test_args, TRUE);
    test_args = NULL;
}

static
void
test_add_string(
    const char* str)
{
    TestArg arg = { 's', 0, g_strdup(str ? str : "(null)") };

    g_array_append_val(test_args, arg);
}

GBinderLocalRequest*
gbinder_client_new_request2(
    GBinderClient* client,
    guint32 code)
{
    test_client = client;
    test_req_code = (gint32)code;
    return (GBinderLocalRequest*)&test_request;
}

void
gbinder_local_request_init_writer(
    GBinderLocalRequest* request,
    GBinderWriter* writer)
{
    g_assert(request == (GBinderLocalRequest*)&test_request);
    memset(writer, 0, sizeof(*writer));
}

void
gbinder_local_request_unref(
    GBinderLocalRequest* request)
{
    g_assert(request == (GBinderLocalRequest*)&test_request);
}

gulong
gbinder_client_transact(
    GBinderClient* client,
    guint32 code,
    guint32 flags,
    GBinderLocalRequest* req,
    GBinderClientReplyFunc reply,
    GDestroyNotify destroy,
    void* user_data)
{
    g_assert(client == test_client);
    g_assert(req == (GBinderLocalRequest*)&test_request);
    g_assert_cmpuint(flags, == ,GBINDER_TX_FLAG_ONEWAY);
    test_tx_code = (gint32)code;
    test_tx_count++;
    return 1;
}

void
gbinder_client_unref(
    GBinderClient* client)
{
}

void
gbinder_writer_append_int32(
    GBinderWriter* writer,
    guint32 value)
{
    TestArg arg = { 'i', (gint32)value, NULL };

    g_array_append_val(test_args, arg);
}

void
gbinder_writer_append_string16(
    GBinderWriter* writer,
    const char* utf8)
{
    test_add_string(utf8);
}

void
gbinder_writer_append_hidl_string_copy(
    GBinderWriter* writer,
    const char* str)
{
    test_add_string(str);
}

void
gbinder_writer_append_hidl_string_vec(
    GBinderWriter* writer,
    const char* data[],
    gssize count)
{
    gssize i;

    /* A vector shows as its count, then the strings */
    gbinder_writer_append_int32(writer, (guint32)count);
    for (i = 0; i < count; i++) {
        test_add_string(data[i]);
    }
}

void*
gbinder_writer_malloc(
    GBinderWriter* writer,
    gsize size)
{
    void* ptr = g_malloc(size);

    test_allocs = g_slist_prepend(test_allocs, ptr);
    return ptr;
}

char*
gbinder_writer_strdup(
    GBinderWriter* writer,
    const char* str)
{
    char* copy = g_strdup(str);

    test_allocs = g_slist_prepend(test_allocs, copy);
    return copy;
}

static
void
test_assert_int(
    guint i,
    gint32 value)
{
    const TestArg* arg;

    g_assert_cmpuint(i, < ,test_args->len);
    arg = &g_array_index(test_args, TestArg, i);
    g_assert_cmpint(arg->type, == ,'i');
    g_assert_cmpint(arg->i, == ,value);
}

static
void
test_assert_string(
    guint i,
    const char* value)
{
    const TestArg* arg;

    g_assert_cmpuint(i, < ,test_args->len);
    arg = &g_array_index(test_args, TestArg, i);
    g_assert_cmpint(arg->type, == ,'s');
    g_assert_cmpstr(arg->s, == ,value);
}

/* The serial, which is all there is before the arguments */
static
gint32
test_serial(void)
{
    const TestArg* arg;

    g_assert_cmpuint(test_args->len, > ,0);
    arg = &g_array_index(test_args, TestArg, 0);
    g_assert_cmpint(arg->type, == ,'i');
    return arg->i;
}

/*==========================================================================*
 * Stubs
 *==========================================================================*/

void ofono_debug(const char* format, ...) {}
void ofono_warn(const char* format, ...) {}
void ofono_error(const char* format, ...) {}
void ofono_encode_hex(const void* in, unsigned int n, char out[]) {}

void binder_copy_hidl_string(GBinderWriter* writer, GBinderHidlString* dest,
    const char* src) {}
void binder_append_hidl_string_with_parent(GBinderWriter* writer,
    const GBinderHidlString* str, guint32 index, guint32 offset) {}

DBusExt* dbus_ext_new(MtkRadioExt* radio, const char* slot,
    AtCommandDispatchFunc dispatch) { return NULL; }
void dbus_ext_free(DBusExt* self) {}
gboolean dbus_ext_handle_atci_response(DBusExt* self, guint32 serial,
    gboolean ok, const void* response, gsize len) { return FALSE; }
void dbus_ext_handle_eireg(DBusExt* self, const gint32* info,
    gsize count) {}
void dbus_ext_handle_call_rat(DBusExt* self, int domain, int rat) {}

/*==========================================================================*
 * Tests
 *==========================================================================*/

static
MtkRadioExt*
test_radio_new(
    const MtkRadioExtIface* iface)
{
    MtkRadioExt* self = g_object_new(mtk_radio_ext_get_type(), NULL);

    self->slot = g_strdup(iface->type == MTK_RADIO_IFACE_AIDL ? "slot1" :
        "imsSlot1");
    self->iface_type = iface->type;
    self->iface_version = iface->version;
    self->iface = iface;
    self->client = IMS_CLIENT;
    if (iface->type == MTK_RADIO_IFACE_AIDL) {
        self->voice_client = VOICE_CLIENT;
    }
    test_args_reset();
    return self;
}

static
void
test_radio_free(
    MtkRadioExt* self)
{
    mtk_radio_ext_unref(self);
}

/* The transaction went out once, to the IMS interface, with this code */
static
void
test_assert_sent(
    gint32 code)
{
    g_assert_cmpuint(test_tx_count, == ,1);
    g_assert(test_client == IMS_CLIENT);
    g_assert_cmpint(test_req_code, == ,code);
    g_assert_cmpint(test_tx_code, == ,code);
}

static
void
test_aidl_wifi_ip_address(void)
{
    MtkRadioExt* radio = test_radio_new(&mtk_radio_ext_iface_aidl);
    gint32 serial;
    guint i;

    /* IMtkRadioExIms.setWifiIpAddress is transaction 54 */
    mtk_radio_ext_set_wifi_ip_address(radio, "wlan0", "192.168.1.24", 24,
        "192.168.1.1", "2001:db8::2", 64, "fe80::1", 3,
        "8.8.8.8,192.168.1.1,2001:db8::53");
    test_assert_sent(54);
    serial = test_serial();
    g_assert_cmpint(serial, != ,0);
    /* serial, String[9], clientId */
    g_assert_cmpuint(test_args->len, == ,12);
    test_assert_int(1, 9);
    test_assert_string(2, "wlan0");
    test_assert_string(3, "192.168.1.24");
    test_assert_string(4, "2001:db8::2");
    test_assert_string(5, "24");
    test_assert_string(6, "64");
    test_assert_string(7, "192.168.1.1");
    test_assert_string(8, "fe80::1");
    test_assert_string(9, "3");
    test_assert_string(10, "\"8.8.8.8\",\"192.168.1.1\",\"2001:db8::53\"");
    test_assert_int(11, 1);

    /* Without IPv6 its three fields are empty, whatever the prefix says */
    test_args_reset();
    mtk_radio_ext_set_wifi_ip_address(radio, "wlan0", "192.168.1.24", 24,
        "192.168.1.1", NULL, 64, NULL, 1, "192.168.1.1");
    test_assert_sent(54);
    g_assert_cmpint(test_serial(), != ,serial);
    g_assert_cmpuint(test_args->len, == ,12);
    test_assert_int(1, 9);
    test_assert_string(3, "192.168.1.24");
    test_assert_string(4, "");
    test_assert_string(5, "24");
    test_assert_string(6, "");
    test_assert_string(7, "192.168.1.1");
    test_assert_string(8, "");
    test_assert_string(9, "1");
    test_assert_string(10, "\"192.168.1.1\"");
    test_assert_int(11, 1);

    /* An address without a gateway, and nothing at all */
    test_args_reset();
    mtk_radio_ext_set_wifi_ip_address(radio, "wlan0", "192.168.1.24", 24,
        NULL, "2001:db8::2", 56, "", 0, NULL);
    test_assert_string(4, "2001:db8::2");
    test_assert_string(6, "56");
    test_assert_string(7, "");
    test_assert_string(8, "");
    test_assert_string(9, "0");
    test_assert_string(10, "\"\"");
    test_args_reset();
    mtk_radio_ext_set_wifi_ip_address(radio, "wlan0", NULL, 0, NULL, NULL,
        0, NULL, 0, NULL);
    test_assert_sent(54);
    g_assert_cmpuint(test_args->len, == ,12);
    for (i = 3; i <= 8; i++) {
        test_assert_string(i, (i == 5) ? "0" : "");
    }
    test_radio_free(radio);
}

static
void
test_aidl_wfc_config(void)
{
    MtkRadioExt* radio = test_radio_new(&mtk_radio_ext_iface_aidl);

    /* IMtkRadioExIms.setWfcConfig is transaction 51 */
    mtk_radio_ext_set_wfc_config(radio, WFC_CONFIG_LOCATION_SETTING,
        "locenable", "1");
    test_assert_sent(51);
    /* serial, setting, ifName, value, clientId */
    g_assert_cmpuint(test_args->len, == ,5);
    g_assert_cmpint(test_serial(), != ,0);
    test_assert_int(1, 1);
    test_assert_string(2, "locenable");
    test_assert_string(3, "1");
    test_assert_int(4, 1);

    test_args_reset();
    mtk_radio_ext_set_wfc_config(radio, WFC_CONFIG_WIFI_APM_STATE, "wlan0",
        "0");
    test_assert_sent(51);
    test_assert_int(1, 4);
    test_assert_string(2, "wlan0");
    test_assert_string(3, "0");
    test_radio_free(radio);

    /* No radio, nothing to do */
    test_args_reset();
    mtk_radio_ext_set_wfc_config(NULL, WFC_CONFIG_LOCATION_SETTING,
        "locenable", "1");
    mtk_radio_ext_set_wifi_ip_address(NULL, "wlan0", "192.168.1.24", 24,
        "192.168.1.1", NULL, 0, NULL, 0, NULL);
    mtk_radio_ext_set_wifi_enabled(NULL, "wlan0", TRUE, FALSE);
    g_assert_cmpuint(test_tx_count, == ,0);
    g_assert_cmpuint(test_args->len, == ,0);
}

static
void
test_aidl_wifi_enabled(void)
{
    MtkRadioExt* radio = test_radio_new(&mtk_radio_ext_iface_aidl);

    /* IMtkRadioExIms.setWifiEnabled is transaction 53 */
    mtk_radio_ext_set_wifi_enabled(radio, "wlan0", TRUE, FALSE);
    test_assert_sent(53);
    /* serial, ifName, isWifiEnabled, the cause, clientId */
    g_assert_cmpuint(test_args->len, == ,5);
    test_assert_string(1, "wlan0");
    test_assert_int(2, 1);
    test_assert_int(3, (gint32)mtk_util_wifi_enable_cause(TRUE, FALSE));
    test_assert_int(4, 1);

    test_args_reset();
    mtk_radio_ext_set_wifi_enabled(radio, "wlan0", FALSE, TRUE);
    test_assert_sent(53);
    test_assert_int(2, 0);
    test_assert_int(3, (gint32)mtk_util_wifi_enable_cause(FALSE, TRUE));
    test_radio_free(radio);
}

typedef struct test_hidl {
    const MtkRadioExtIface* iface;
    gint32 wifi_ip_address;
    gint32 wfc_config;
} TestHidl;

static
void
test_hidl_wfc_config(
    gconstpointer data)
{
    const TestHidl* test = data;
    MtkRadioExt* radio = test_radio_new(test->iface);

    mtk_radio_ext_set_wfc_config(radio, WFC_CONFIG_LOCATION_SETTING,
        "locenable", "1");
    test_assert_sent(test->wfc_config);
    /* serial, setting, ifName, value, and no client id over HIDL */
    g_assert_cmpuint(test_args->len, == ,4);
    g_assert_cmpint(test_serial(), != ,0);
    test_assert_int(1, 1);
    test_assert_string(2, "locenable");
    test_assert_string(3, "1");
    test_radio_free(radio);
}

static
void
test_hidl_wifi_ip_address(
    gconstpointer data)
{
    const TestHidl* test = data;
    MtkRadioExt* radio = test_radio_new(test->iface);
    const gboolean v3 = (test->iface == &mtk_radio_ext_iface_hidl_3_0);
    guint at;

    mtk_radio_ext_set_wifi_ip_address(radio, "wlan0", "192.168.1.24", 24,
        "192.168.1.1", "2001:db8::2", 64, "fe80::1", 2,
        "8.8.8.8,2001:db8::53");
    test_assert_sent(test->wifi_ip_address);
    g_assert_cmpint(test_serial(), != ,0);
    /* 3.0 has the nine in a vector, 1.x and 2.x one after the other */
    at = 1;
    if (v3) {
        g_assert_cmpuint(test_args->len, == ,11);
        test_assert_int(at++, 9);
    } else {
        g_assert_cmpuint(test_args->len, == ,10);
    }
    test_assert_string(at++, "wlan0");
    test_assert_string(at++, "192.168.1.24");
    test_assert_string(at++, "2001:db8::2");
    if (v3) {
        test_assert_string(at++, "24");
        test_assert_string(at++, "64");
    } else {
        test_assert_int(at++, 24);
        test_assert_int(at++, 64);
    }
    test_assert_string(at++, "192.168.1.1");
    test_assert_string(at++, "fe80::1");
    if (v3) {
        test_assert_string(at++, "2");
    } else {
        test_assert_int(at++, 2);
    }
    test_assert_string(at++, "\"8.8.8.8\",\"2001:db8::53\"");
    g_assert_cmpuint(at, == ,test_args->len);
    test_radio_free(radio);
}

static const TestHidl test_hidl_1_0 =
    { &mtk_radio_ext_iface_hidl_1_0, 143, 144 };
static const TestHidl test_hidl_2_0 =
    { &mtk_radio_ext_iface_hidl_2_0, 144, 145 };
static const TestHidl test_hidl_3_0 =
    { &mtk_radio_ext_iface_hidl_3_0, 140, 141 };

#define TEST_(name) "/radio_ext/" name

int main(int argc, char* argv[])
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    g_test_add_func(TEST_("aidl_wifi_ip_address"),
        test_aidl_wifi_ip_address);
    g_test_add_func(TEST_("aidl_wfc_config"), test_aidl_wfc_config);
    g_test_add_func(TEST_("aidl_wifi_enabled"), test_aidl_wifi_enabled);
    g_test_add_data_func(TEST_("hidl_1_0_wfc_config"), &test_hidl_1_0,
        test_hidl_wfc_config);
    g_test_add_data_func(TEST_("hidl_2_0_wfc_config"), &test_hidl_2_0,
        test_hidl_wfc_config);
    g_test_add_data_func(TEST_("hidl_3_0_wfc_config"), &test_hidl_3_0,
        test_hidl_wfc_config);
    g_test_add_data_func(TEST_("hidl_1_0_wifi_ip_address"), &test_hidl_1_0,
        test_hidl_wifi_ip_address);
    g_test_add_data_func(TEST_("hidl_2_0_wifi_ip_address"), &test_hidl_2_0,
        test_hidl_wifi_ip_address);
    g_test_add_data_func(TEST_("hidl_3_0_wifi_ip_address"), &test_hidl_3_0,
        test_hidl_wifi_ip_address);
    ret = g_test_run();
    test_args_free();
    return ret;
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
