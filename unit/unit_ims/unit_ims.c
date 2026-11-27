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

#include "test_radio_ext.h"
#include "mtk_ims.h"
#include "mtk_util.h"

#include <binder_ext_ims.h>

#include <ofono/netreg.h>
#include <ofono/sim.h>
#include <ofono/watch.h>

#include <string.h>

/*==========================================================================*
 * oFono's watch and what the country comes from
 *==========================================================================*/

static int test_watch_live;
static char* test_watch_path;
static const char* test_net_mcc;
static const char* test_sim_mcc;
static gboolean test_no_netreg;
static char* test_database;

/* Never looked into, only compared */
#define TEST_NETREG ((struct ofono_netreg*)&test_net_mcc)
#define TEST_SIM ((struct ofono_sim*)&test_sim_mcc)

struct ofono_watch*
ofono_watch_new(
    const char* path)
{
    struct ofono_watch* watch = g_new0(struct ofono_watch, 1);

    test_watch_live++;
    g_free(test_watch_path);
    test_watch_path = g_strdup(path);
    watch->netreg = test_no_netreg ? NULL : TEST_NETREG;
    watch->sim = TEST_SIM;
    return watch;
}

void
ofono_watch_unref(
    struct ofono_watch* watch)
{
    g_assert(watch);
    test_watch_live--;
    g_free(watch);
}

const char*
ofono_netreg_get_mcc(
    struct ofono_netreg* netreg)
{
    g_assert(netreg == TEST_NETREG);
    return test_net_mcc;
}

const char*
ofono_sim_get_mcc(
    struct ofono_sim* sim)
{
    g_assert(sim == TEST_SIM);
    return test_sim_mcc;
}

char*
mtk_util_modem_path(
    const char* slot)
{
    return !g_strcmp0(slot, "imsSlot1") ? g_strdup("/ril_0") : NULL;
}

char*
mtk_util_country_for_mcc(
    const char* database,
    const char* mcc)
{
    g_free(test_database);
    test_database = g_strdup(database);
    if (!g_strcmp0(mcc, "204")) {
        return g_strdup("NL");
    } else if (!g_strcmp0(mcc, "262")) {
        return g_strdup("DE");
    }
    return NULL;
}

static int completed;
static int destroyed;
static int state_changes;
static BINDER_EXT_IMS_RESULT last_result;

static
void
on_complete(
    BinderExtIms* ext,
    BINDER_EXT_IMS_RESULT result,
    void* user_data)
{
    completed++;
    last_result = result;
}

static
void
on_destroy(
    void* user_data)
{
    destroyed++;
}

static
void
on_state(
    BinderExtIms* ext,
    void* user_data)
{
    state_changes++;
}

static
BinderExtIms*
setup_slot(
    const char* slot,
    const char* wifi)
{
    completed = destroyed = state_changes = 0;
    test_nm_initialized = test_nm_freed = 0;
    test_nm_found = TRUE;
    test_cm_created = test_cm_live = 0;
    test_wifi_interface = wifi;
    test_net_mcc = test_sim_mcc = NULL;
    test_no_netreg = FALSE;
    return mtk_ims_new(slot, test_radio_new());
}

static
BinderExtIms*
setup(
    const char* wifi)
{
    return setup_slot("imsSlot1", wifi);
}

static
void
teardown(
    BinderExtIms* ext)
{
    binder_ext_ims_unref(ext);
    g_assert_cmpint(test_radio.handlers, == ,0);
    g_assert_cmpint(test_radio.refs, == ,1);
    g_assert_cmpint(test_watch_live, == ,0);
    g_clear_pointer(&test_watch_path, g_free);
    g_clear_pointer(&test_database, g_free);
}

static
guint
set_reg(
    BinderExtIms* ext,
    BINDER_EXT_IMS_REGISTRATION reg)
{
    return binder_ext_ims_set_registration(ext, reg, on_complete, on_destroy,
        NULL);
}

static
void
test_register(void)
{
    BinderExtIms* ext = setup("");

    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    g_assert_cmpint(test_radio.cfg_feature, == ,1);
    g_assert_cmpint(test_radio.wifi_enabled, == ,0);
    g_assert_cmpint(test_nm_initialized, == ,0);
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(completed, == ,1);
    g_assert_cmpint(last_result, == ,BINDER_EXT_IMS_RESULT_OK);
    g_assert_cmpint(destroyed, == ,1);

    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    test_radio_complete(RADIO_ERROR_GENERIC_FAILURE, 0);
    g_assert_cmpint(last_result, == ,BINDER_EXT_IMS_RESULT_ERROR);
    teardown(ext);
}

static
void
test_submit_failure(void)
{
    BinderExtIms* ext = setup("");

    test_radio.fail_submit = TRUE;
    g_assert_cmpuint(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON), == ,0);
    g_assert_cmpint(completed, == ,0);
    g_assert_cmpint(destroyed, == ,0);
    teardown(ext);
}

static
void
test_cancel(void)
{
    BinderExtIms* ext = setup("");
    const guint id = set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON);

    binder_ext_ims_cancel(ext, id);
    g_assert_cmpint(test_radio.cancelled, == ,1);
    g_assert_cmpint(completed, == ,0);
    g_assert_cmpint(destroyed, == ,1);
    teardown(ext);
}

static
void
test_network_manager(void)
{
    BinderExtIms* ext = setup("wlan0");

    /* Every registration must drop the previous watch first */
    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(test_nm_initialized, == ,1);
    g_assert_cmpint(test_nm_freed, == ,1);
    g_assert_cmpint(test_radio.cfg_feature, == ,2);
    g_assert_cmpint(test_radio.wifi_enabled, == ,1);
    g_assert(test_radio.last_wifi_on);

    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(test_nm_initialized, == ,2);
    g_assert_cmpint(test_nm_freed, == ,2);

    /* Nothing to watch when IMS is being turned off */
    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_OFF));
    g_assert_cmpint(test_radio.wifi_enabled, == ,3);
    g_assert(!test_radio.last_wifi_on);
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(test_nm_initialized, == ,2);
    g_assert_cmpint(test_nm_freed, == ,3);
    teardown(ext);
}

static
void
test_connman(void)
{
    BinderExtIms* ext = setup("wlan0");

    /* NetworkManager is there: no ConnMan */
    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(test_cm_created, == ,0);

    /* It's not: ConnMan gives the modem the address */
    test_nm_found = FALSE;
    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(test_cm_created, == ,1);
    g_assert_cmpint(test_cm_live, == ,1);
    test_radio.wifi_ip = 0;
    test_cm_address("192.168.1.244");
    g_assert_cmpint(test_radio.wifi_ip, == ,1);

    /* Each registration replaces the watch */
    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(test_cm_created, == ,2);
    g_assert_cmpint(test_cm_live, == ,1);

    /* None when IMS is being turned off */
    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_OFF));
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(test_cm_created, == ,2);
    g_assert_cmpint(test_cm_live, == ,0);

    /* And none left behind */
    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(test_cm_live, == ,1);
    teardown(ext);
    g_assert_cmpint(test_cm_live, == ,0);
}

static
void
test_long_interface(void)
{
    /* Valid for the property, too long for a 32 byte buffer */
    char name[92]; /* PROP_VALUE_MAX */
    BinderExtIms* ext;

    memset(name, 'w', sizeof(name) - 1);
    name[sizeof(name) - 1] = 0;
    ext = setup(name);
    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    test_radio_complete(RADIO_ERROR_NONE, 0);
    teardown(ext);
}

static
void
test_state(void)
{
    BinderExtIms* ext = setup("");

    binder_ext_ims_add_state_handler(ext, on_state, NULL);
    g_assert_cmpint(binder_ext_ims_get_state(ext), == ,
        BINDER_EXT_IMS_STATE_NOT_REGISTERED);

    test_radio_ims_reg_status(IMS_REGISTERING);
    g_assert_cmpint(binder_ext_ims_get_state(ext), == ,
        BINDER_EXT_IMS_STATE_REGISTERING);
    test_radio_ims_reg_status(IMS_REGISTERED);
    g_assert_cmpint(binder_ext_ims_get_state(ext), == ,
        BINDER_EXT_IMS_STATE_REGISTERED);
    g_assert_cmpint(state_changes, == ,2);

    /* No change, no signal */
    test_radio_ims_reg_status(IMS_REGISTERED);
    g_assert_cmpint(state_changes, == ,2);

    test_radio_ims_reg_status(IMS_REGISTER_FAIL);
    g_assert_cmpint(binder_ext_ims_get_state(ext), == ,
        BINDER_EXT_IMS_STATE_NOT_REGISTERED);
    teardown(ext);
}

static
void
test_location(void)
{
    BinderExtIms* ext = setup("");

    g_assert_cmpstr(test_watch_path, == ,"/ril_0");

    /* The country of the network we're on */
    test_net_mcc = "204";
    test_sim_mcc = "262";
    test_radio_location_request("100", "0");
    g_assert_cmpint(test_radio.locations, == ,1);
    g_assert_cmpstr(test_radio.last_account, == ,"100");
    g_assert_cmpstr(test_radio.last_flag, == ,"0");
    g_assert_cmpstr(test_radio.last_country, == ,"NL");
    g_assert_cmpstr(test_database, == ,
        "/usr/share/mobile-broadband-provider-info/serviceproviders.xml");

    /* Or else of the SIM's, or none: answered all the same */
    test_net_mcc = NULL;
    test_radio_location_request("1", "1");
    g_assert_cmpstr(test_radio.last_country, == ,"DE");
    test_sim_mcc = NULL;
    test_radio_location_request("1", "1");
    g_assert_cmpstr(test_radio.last_country, == ,"(null)");
    test_net_mcc = "310";
    test_radio_location_request("1", "1");
    g_assert_cmpstr(test_radio.last_country, == ,"(null)");
    g_assert_cmpint(test_radio.locations, == ,4);
    teardown(ext);

    /* No network registration at all: the SIM's */
    test_no_netreg = TRUE;
    ext = mtk_ims_new("imsSlot1", test_radio_new());
    test_net_mcc = "204";
    test_sim_mcc = "262";
    test_radio_location_request("1", "1");
    g_assert_cmpstr(test_radio.last_country, == ,"DE");
    teardown(ext);
    test_no_netreg = FALSE;

    /* No modem to watch */
    ext = setup_slot("bogus", "");
    g_assert_cmpint(test_watch_live, == ,0);
    test_net_mcc = "204";
    test_radio_location_request("1", "1");
    g_assert_cmpint(test_radio.locations, == ,1);
    g_assert_cmpstr(test_radio.last_country, == ,"(null)");
    teardown(ext);
}

int
main(
    int argc,
    char* argv[])
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/ims/register", test_register);
    g_test_add_func("/ims/submit_failure", test_submit_failure);
    g_test_add_func("/ims/cancel", test_cancel);
    g_test_add_func("/ims/network_manager", test_network_manager);
    g_test_add_func("/ims/connman", test_connman);
    g_test_add_func("/ims/long_interface", test_long_interface);
    g_test_add_func("/ims/state", test_state);
    g_test_add_func("/ims/location", test_location);
    return g_test_run();
}
