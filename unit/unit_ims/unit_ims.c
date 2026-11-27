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

#include <binder_ext_ims.h>

#include <string.h>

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
setup(
    const char* wifi)
{
    completed = destroyed = state_changes = 0;
    test_nm_initialized = test_nm_freed = 0;
    test_nm_found = TRUE;
    test_cm_created = test_cm_live = 0;
    test_wifi_interface = wifi;
    return mtk_ims_new("imsSlot1", test_radio_new());
}

static
void
teardown(
    BinderExtIms* ext)
{
    binder_ext_ims_unref(ext);
    g_assert_cmpint(test_radio.handlers, == ,0);
    g_assert_cmpint(test_radio.refs, == ,1);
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
    /* No Wi-Fi interface, so no VoWiFi */
    g_assert(test_radio.last_enabled);
    g_assert(!test_radio.last_vowifi);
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
    g_assert(test_radio.last_enabled);
    g_assert(test_radio.last_vowifi);

    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_ON));
    test_radio_complete(RADIO_ERROR_NONE, 0);
    g_assert_cmpint(test_nm_initialized, == ,2);
    g_assert_cmpint(test_nm_freed, == ,2);

    /* Nothing to watch when IMS is being turned off */
    g_assert(set_reg(ext, BINDER_EXT_IMS_REGISTRATION_OFF));
    g_assert(!test_radio.last_enabled);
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
    return g_test_run();
}
