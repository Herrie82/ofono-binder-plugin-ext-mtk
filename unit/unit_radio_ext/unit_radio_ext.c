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
 * MtkRadioExt over AIDL, against a libgbinder that records what is sent
 * and hands the callbacks parcels laid out the way the Brax3's MediaTek
 * RIL sends them.
 */

#include "fake_gbinder.h"
#include "mtk_radio_ext.h"
#include "mtk_radio_ext_types.h"

#include <gbinder_types.h>
#include <radio_types.h>

#include <string.h>

#define IMS "vendor.mediatek.hardware.mtkradioex.ims.IMtkRadioExIms"
#define VOICE "vendor.mediatek.hardware.mtkradioex.voice.IMtkRadioExVoice"
#define MODEM "vendor.mediatek.hardware.mtkradioex.modem.IMtkRadioExModem"
#define MTK_RADIO_HIDL "vendor.mediatek.hardware.mtkradioex@3.0::IMtkRadioEx"

static const char* const all_services[] = {
    IMS "/slot1", VOICE "/slot1", MODEM "/slot1", NULL
};

static int results;
static int last_result;
static guint last_msg_ref;
static int destroyed;

/*==========================================================================*
 * Parcels, as android.os.Parcel writes them
 *==========================================================================*/

static
void
put_int32(
    GByteArray* buf,
    gint32 value)
{
    g_byte_array_append(buf, (const guint8*)&value, sizeof(value));
}

static
void
put_string(
    GByteArray* buf,
    const char* str)
{
    if (str) {
        glong len = 0;
        gunichar2* units = g_utf8_to_utf16(str, -1, NULL, &len, NULL);
        const gsize bytes = (len + 1) * 2;
        static const guint8 pad[4] = { 0 };

        put_int32(buf, len);
        g_byte_array_append(buf, (const guint8*)units, bytes);
        g_byte_array_append(buf, pad, ((bytes + 3) & ~3) - bytes);
        g_free(units);
    } else {
        put_int32(buf, -1);
    }
}

static
void
put_bytes(
    GByteArray* buf,
    const void* bytes,
    guint len)
{
    static const guint8 pad[4] = { 0 };

    put_int32(buf, len);
    g_byte_array_append(buf, bytes, len);
    g_byte_array_append(buf, pad, ((len + 3) & ~3) - len);
}

static
guint
begin(
    GByteArray* buf)
{
    const guint start = buf->len + 4;

    put_int32(buf, 1);
    put_int32(buf, 0);
    return start;
}

static
void
end(
    GByteArray* buf,
    guint start)
{
    const gint32 size = buf->len - start;

    memcpy(buf->data + start, &size, sizeof(size));
}

static
void
put_response_info(
    GByteArray* buf,
    gint32 type,
    gint32 serial,
    gint32 error)
{
    const guint start = begin(buf);

    put_int32(buf, type);
    put_int32(buf, serial);
    put_int32(buf, error);
    end(buf, start);
}

static
int
deliver(
    const char* iface,
    guint code,
    GByteArray* buf)
{
    const int status = fake_deliver(iface, code, buf->data, buf->len);

    g_byte_array_free(buf, TRUE);
    return status;
}

/* A response with nothing after its RadioResponseInfo */
static
int
respond(
    const char* iface,
    guint code,
    gint32 type,
    gint32 serial,
    gint32 error)
{
    GByteArray* buf = g_byte_array_new();

    put_response_info(buf, type, serial, error);
    return deliver(iface, code, buf);
}

/*==========================================================================*
 * Common
 *==========================================================================*/

static
void
on_result(
    MtkRadioExt* radio,
    int result,
    void* user_data)
{
    results++;
    last_result = result;
}

static
void
on_sms_result(
    MtkRadioExt* radio,
    int result,
    guint msg_ref,
    void* user_data)
{
    results++;
    last_result = result;
    last_msg_ref = msg_ref;
}

static
void
on_destroy(
    gpointer user_data)
{
    destroyed++;
}

static
MtkRadioExt*
setup_with(
    const char* const* services)
{
    MtkRadioExt* radio;

    fake_gbinder_reset();
    fake_services = services;
    results = destroyed = 0;
    last_result = -100;
    last_msg_ref = 0;
    radio = mtk_radio_ext_new_aidl("/dev/binder", "imsSlot1", "slot1");
    g_assert(radio);
    return radio;
}

static
MtkRadioExt*
setup(void)
{
    return setup_with(all_services);
}

static
void
teardown(
    MtkRadioExt* radio)
{
    mtk_radio_ext_unref(radio);
    /* Nothing is left for the modem to call */
    g_assert_cmpuint(fake_local_objects(), == ,0);
}

/* Checks the last transaction, minus its leading serial */
static
void
assert_tx(
    const char* iface,
    guint code,
    const char* args_after_serial)
{
    const FakeTx* tx = fake_last_tx();
    const char* args = strchr(tx->args, ' ');

    g_assert_cmpstr(tx->iface, == ,iface);
    g_assert_cmpuint(tx->code, == ,code);
    g_assert(tx->args[0] == 'i');
    g_assert_cmpstr(args ? args + 1 : "", == ,args_after_serial);
}

/*==========================================================================*
 * Tests
 *==========================================================================*/

static
void
test_connect(void)
{
    MtkRadioExt* radio = setup();
    const FakeTx* tx;

    /* Four callback registrations, then the registration reports */
    g_assert_cmpuint(fake_txs->len, == ,5);
    tx = g_ptr_array_index(fake_txs, 0);
    g_assert_cmpstr(tx->iface, == ,IMS);
    g_assert_cmpuint(tx->code, == ,MTK_AIDL_IMS_REQ_SET_RESPONSE_FUNCTIONS_MTK);
    g_assert_cmpstr(tx->args, == ,"o<" MTK_AIDL_IMS_RESPONSE "> o<"
        MTK_AIDL_IMS_INDICATION ">");
    g_assert(!tx->oneway);
    /* Wi-Fi calling, on the same interface */
    tx = g_ptr_array_index(fake_txs, 1);
    g_assert_cmpstr(tx->iface, == ,IMS);
    g_assert_cmpuint(tx->code, == ,MTK_AIDL_IMS_REQ_SET_RESPONSE_FUNCTIONS_MWI);
    g_assert_cmpstr(tx->args, == ,"o<" MTK_AIDL_MWI_RESPONSE "> o<"
        MTK_AIDL_MWI_INDICATION ">");
    g_assert(!tx->oneway);
    tx = g_ptr_array_index(fake_txs, 2);
    g_assert_cmpstr(tx->iface, == ,VOICE);
    g_assert_cmpuint(tx->code, == ,
        MTK_AIDL_VOICE_REQ_SET_RESPONSE_FUNCTIONS_MTK_IMS);
    g_assert_cmpstr(tx->args, == ,"o<" MTK_AIDL_VOICE_RESPONSE "> o<"
        MTK_AIDL_VOICE_INDICATION ">");
    tx = g_ptr_array_index(fake_txs, 3);
    g_assert_cmpstr(tx->iface, == ,MODEM);
    g_assert_cmpuint(tx->code, == ,
        MTK_AIDL_MODEM_REQ_SET_RESPONSE_FUNCTIONS_FOR_ATCI);
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_IMS_REGISTRATION_REPORT, "i1");
    g_assert(fake_last_tx()->oneway);

    g_assert_cmpuint(fake_local_objects(), == ,8);
    g_assert(fake_at_dispatch);
    teardown(radio);
}

static
void
test_connect_partly(void)
{
    static const char* const no_modem[] = {
        IMS "/slot1", VOICE "/slot1", NULL
    };
    static const char* const no_voice[] = { IMS "/slot1", NULL };
    MtkRadioExt* radio = setup_with(no_modem);
    guint32 serial = 5;

    /* Still IMS, but no AT commands */
    g_assert_cmpuint(fake_local_objects(), == ,6);
    g_assert(!fake_at_dispatch(radio, serial, "AT"));
    teardown(radio);

    fake_gbinder_reset();
    fake_services = no_voice;
    g_assert(!mtk_radio_ext_new_aidl("/dev/binder", "imsSlot1", "slot1"));
    g_assert_cmpuint(fake_local_objects(), == ,0);
    fake_services = NULL;
    g_assert(!mtk_radio_ext_new_aidl("/dev/binder", "imsSlot1", "slot1"));
}

static
void
test_set_enabled(void)
{
    MtkRadioExt* radio = setup();
    gint32 serial;

    /* VoLTE, SMS and IMS itself, VoWiFi only when asked for */
    g_assert(mtk_radio_ext_set_enabled(radio, TRUE, FALSE, on_result,
        on_destroy, NULL));
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_IMS_CFG, "b1 b0 b0 b0 b1 b1 i1");
    serial = fake_tx_serial(fake_last_tx());

    /* The right serial with the wrong code completes nothing */
    g_assert_cmpint(respond(MTK_AIDL_IMS_RESPONSE,
        MTK_AIDL_IMS_RESP_SET_IMS_CFG_FEATURE_VALUE, RADIO_RESP_SOLICITED,
        serial, RADIO_ERROR_NONE), == ,GBINDER_STATUS_FAILED);
    g_assert_cmpint(results, == ,0);

    g_assert_cmpint(respond(MTK_AIDL_IMS_RESPONSE,
        MTK_AIDL_IMS_RESP_SET_IMS_CFG, RADIO_RESP_SOLICITED, serial,
        RADIO_ERROR_NONE), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(results, == ,1);
    g_assert_cmpint(last_result, == ,RADIO_ERROR_NONE);
    g_assert_cmpint(destroyed, == ,1);

    /* Once is enough */
    g_assert_cmpint(respond(MTK_AIDL_IMS_RESPONSE,
        MTK_AIDL_IMS_RESP_SET_IMS_CFG, RADIO_RESP_SOLICITED, serial,
        RADIO_ERROR_NONE), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(results, == ,1);

    g_assert(mtk_radio_ext_set_enabled(radio, TRUE, TRUE, on_result,
        on_destroy, NULL));
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_IMS_CFG, "b1 b0 b1 b0 b1 b1 i1");
    respond(MTK_AIDL_IMS_RESPONSE, MTK_AIDL_IMS_RESP_SET_IMS_CFG,
        RADIO_RESP_SOLICITED, fake_tx_serial(fake_last_tx()),
        RADIO_ERROR_GENERIC_FAILURE);
    g_assert_cmpint(last_result, == ,RADIO_ERROR_GENERIC_FAILURE);

    /* Off is off for everything, VoWiFi or not */
    g_assert(mtk_radio_ext_set_enabled(radio, FALSE, TRUE, on_result,
        on_destroy, NULL));
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_IMS_CFG, "b0 b0 b0 b0 b0 b0 i1");
    teardown(radio);

    /* Not answered, and torn down: still destroyed exactly once */
    g_assert_cmpint(destroyed, == ,3);
}

static
void
test_submit_failure(void)
{
    MtkRadioExt* radio = setup();

    fake_fail_transact = TRUE;
    g_assert_cmpuint(mtk_radio_ext_set_enabled(radio, TRUE, FALSE,
        on_result, on_destroy, NULL), == ,0);
    /* It's up to the caller to clean up */
    g_assert_cmpint(results, == ,0);
    g_assert_cmpint(destroyed, == ,0);
    teardown(radio);
}

static
void
test_bad_response(void)
{
    static const guint8 cut[] = { 1, 0, 0, 0, 0x10, 0, 0, 0, 0, 0 };
    MtkRadioExt* radio = setup();
    const guint n = fake_txs->len;

    g_assert(mtk_radio_ext_set_enabled(radio, TRUE, FALSE, on_result,
        on_destroy, NULL));
    g_assert_cmpint(fake_deliver(MTK_AIDL_IMS_RESPONSE,
        MTK_AIDL_IMS_RESP_SET_IMS_CFG, cut, sizeof(cut)), == ,
        GBINDER_STATUS_FAILED);
    g_assert_cmpint(fake_deliver(MTK_AIDL_IMS_RESPONSE,
        MTK_AIDL_IMS_RESP_SET_IMS_CFG, NULL, 0), == ,GBINDER_STATUS_FAILED);
    g_assert_cmpint(results, == ,0);
    /* Nothing was acknowledged either */
    g_assert_cmpuint(fake_txs->len, == ,n + 1);
    teardown(radio);
}

static
void
test_response_ack(void)
{
    MtkRadioExt* radio = setup();

    g_assert(mtk_radio_ext_hangup_all(radio, on_result, on_destroy, NULL));
    assert_tx(VOICE, MTK_AIDL_VOICE_REQ_HANGUP_ALL, "i1");

    /* The voice interface is acknowledged on the voice client */
    respond(MTK_AIDL_VOICE_RESPONSE, MTK_AIDL_VOICE_RESP_HANGUP_ALL,
        RADIO_RESP_SOLICITED_ACK_EXP, fake_tx_serial(fake_last_tx()),
        RADIO_ERROR_NONE);
    g_assert_cmpint(results, == ,1);
    g_assert_cmpstr(fake_last_tx()->iface, == ,VOICE);
    g_assert_cmpuint(fake_last_tx()->code, == ,
        MTK_AIDL_VOICE_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK);
    g_assert_cmpstr(fake_last_tx()->args, == ,"");
    teardown(radio);
}

static
void
test_sms_send(void)
{
    static const guint8 tpdu[] = { 0x01, 0x2a, 0x0b };
    MtkRadioExt* radio = setup();
    GByteArray* buf;
    gint32 serial;
    guint start;

    g_assert(mtk_radio_ext_send_ims_sms_ex(radio, NULL, tpdu, sizeof(tpdu),
        on_sms_result, on_destroy, NULL));
    /*
     * ImsSmsMessage { tech 3GPP, no retry, ref 0, no CDMA message, one GSM
     * message { no SMSC, the TPDU in hex } }, then the client id
     */
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SEND_IMS_SMS_EX,
        "{ i0 b0 i0 i0 i1 { s'' s'012A0B' } } i1");
    serial = fake_tx_serial(fake_last_tx());

    /* sendImsSmsExResponse(info, SendSmsResult { 42, null, -1 }) */
    buf = g_byte_array_new();
    put_response_info(buf, RADIO_RESP_SOLICITED, serial, RADIO_ERROR_NONE);
    start = begin(buf);
    put_int32(buf, 42);
    put_string(buf, NULL);
    put_int32(buf, -1);
    end(buf, start);
    g_assert_cmpint(deliver(MTK_AIDL_IMS_RESPONSE,
        MTK_AIDL_IMS_RESP_SEND_IMS_SMS_EX, buf), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(results, == ,1);
    g_assert_cmpint(last_result, == ,RADIO_ERROR_NONE);
    g_assert_cmpuint(last_msg_ref, == ,42);
    g_assert_cmpint(destroyed, == ,1);

    /* A failure may come without a result: no reference then */
    g_assert(mtk_radio_ext_send_ims_sms_ex(radio, NULL, tpdu, sizeof(tpdu),
        on_sms_result, on_destroy, NULL));
    buf = g_byte_array_new();
    put_response_info(buf, RADIO_RESP_SOLICITED,
        fake_tx_serial(fake_last_tx()), RADIO_ERROR_NETWORK_REJECT);
    put_int32(buf, 0);
    deliver(MTK_AIDL_IMS_RESPONSE, MTK_AIDL_IMS_RESP_SEND_IMS_SMS_EX, buf);
    g_assert_cmpint(results, == ,2);
    g_assert_cmpint(last_result, == ,RADIO_ERROR_NETWORK_REJECT);
    g_assert_cmpuint(last_msg_ref, == ,0);
    teardown(radio);
}

static
void
test_sms_no_answer(void)
{
    static const guint8 tpdu[] = { 0x01 };
    MtkRadioExt* radio = setup();
    GTimer* timer;
    gint32 serial;

    g_assert(mtk_radio_ext_send_ims_sms_ex(radio, NULL, tpdu, sizeof(tpdu),
        on_sms_result, on_destroy, NULL));
    serial = fake_tx_serial(fake_last_tx());

    /*
     * The timeout is a second in this build, and a seconds timeout can
     * fire up to a second late. Wait for it, but not forever.
     */
    timer = g_timer_new();
    while (!results && g_timer_elapsed(timer, NULL) < 10) {
        g_main_context_iteration(NULL, TRUE);
    }
    g_timer_destroy(timer);
    g_assert_cmpint(results, == ,1);
    g_assert_cmpint(last_result, == ,MTK_RADIO_EXT_RESULT_NO_ANSWER);
    g_assert_cmpint(destroyed, == ,1);

    /* An answer after that is no one's */
    g_assert_cmpint(respond(MTK_AIDL_IMS_RESPONSE,
        MTK_AIDL_IMS_RESP_SEND_IMS_SMS_EX, RADIO_RESP_SOLICITED, serial,
        RADIO_ERROR_NONE), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(results, == ,1);
    teardown(radio);
}

static
void
test_incoming_call(void)
{
    MtkRadioExt* radio = setup();
    const guint n = fake_txs->len;
    GByteArray* buf = g_byte_array_new();
    guint start;

    /* incomingCallIndication(type, IncomingCallNotification) */
    put_int32(buf, RADIO_IND_UNSOLICITED);
    start = begin(buf);
    put_string(buf, "1");
    put_string(buf, "+31612");
    put_string(buf, "0");
    put_string(buf, "20");
    put_string(buf, "3");
    put_string(buf, NULL);
    put_string(buf, NULL);
    end(buf, start);
    g_assert_cmpint(deliver(MTK_AIDL_VOICE_INDICATION,
        MTK_AIDL_VOICE_IND_INCOMING_CALL_INDICATION, buf), == ,
        GBINDER_STATUS_OK);

    /* setCallIndication(serial, allow, callId, seqNo, cause, client) */
    g_assert_cmpuint(fake_txs->len, == ,n + 1);
    assert_tx(VOICE, MTK_AIDL_VOICE_REQ_SET_CALL_INDICATION,
        "i0 i1 i3 i-1 i1");

    /* One it can't read is not approved */
    buf = g_byte_array_new();
    put_int32(buf, RADIO_IND_UNSOLICITED);
    put_int32(buf, 0);
    deliver(MTK_AIDL_VOICE_INDICATION,
        MTK_AIDL_VOICE_IND_INCOMING_CALL_INDICATION, buf);
    g_assert_cmpuint(fake_txs->len, == ,n + 1);
    teardown(radio);
}

static guint call_id;
static guint call_type;
static guint call_mode;
static char* call_number;

static
void
on_call_info(
    MtkRadioExt* radio,
    guint id,
    CallInfoMsgType type,
    guint mode,
    const char* number,
    void* user_data)
{
    call_id = id;
    call_type = type;
    call_mode = mode;
    g_free(call_number);
    call_number = g_strdup(number);
}

static
void
test_call_info(void)
{
    static const char* const info[] = {
        "2", "130", "0", "0", "1", "20", "+31612", "145"
    };
    MtkRadioExt* radio = setup();
    const gulong id = mtk_radio_ext_add_call_info_handler(radio,
        on_call_info, NULL);
    const guint n = fake_txs->len;
    GByteArray* buf = g_byte_array_new();
    guint i;

    /* callInfoIndication(type, String[] info), acknowledged when asked */
    put_int32(buf, RADIO_IND_ACK_EXP);
    put_int32(buf, G_N_ELEMENTS(info));
    for (i = 0; i < G_N_ELEMENTS(info); i++) {
        put_string(buf, info[i]);
    }
    g_assert_cmpint(deliver(MTK_AIDL_IMS_INDICATION,
        MTK_AIDL_IMS_IND_CALL_INFO_INDICATION, buf), == ,GBINDER_STATUS_OK);
    g_assert_cmpuint(call_id, == ,2);
    g_assert_cmpuint(call_type, == ,130);
    g_assert_cmpuint(call_mode, == ,20);
    g_assert_cmpstr(call_number, == ,"+31612");
    g_assert_cmpuint(fake_txs->len, == ,n + 1);
    g_assert_cmpstr(fake_last_tx()->iface, == ,IMS);
    g_assert_cmpuint(fake_last_tx()->code, == ,
        MTK_AIDL_IMS_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK);

    /* Too short to be one */
    call_id = 0;
    buf = g_byte_array_new();
    put_int32(buf, RADIO_IND_UNSOLICITED);
    put_int32(buf, 2);
    put_string(buf, "3");
    put_string(buf, "130");
    deliver(MTK_AIDL_IMS_INDICATION, MTK_AIDL_IMS_IND_CALL_INFO_INDICATION,
        buf);
    g_assert_cmpuint(call_id, == ,0);

    mtk_radio_ext_remove_handler(radio, id);
    g_free(call_number);
    call_number = NULL;
    teardown(radio);
}

static int new_sms;
static guint new_sms_len;

static
void
on_new_sms(
    MtkRadioExt* radio,
    const void* pdu,
    guint len,
    void* user_data)
{
    new_sms++;
    new_sms_len = len;
}

static
void
test_new_sms(void)
{
    static const guint8 pdu[] = { 0, 0x04, 0x02, 0x81, 0x21, 0x00 };
    MtkRadioExt* radio = setup();
    const gulong id = mtk_radio_ext_add_new_sms_handler(radio, on_new_sms,
        NULL);
    const guint n = fake_txs->len;
    GByteArray* buf = g_byte_array_new();

    new_sms = 0;
    put_int32(buf, RADIO_IND_UNSOLICITED);
    put_bytes(buf, pdu, sizeof(pdu));
    g_assert_cmpint(deliver(MTK_AIDL_IMS_INDICATION,
        MTK_AIDL_IMS_IND_NEW_SMS_EX, buf), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(new_sms, == ,1);
    g_assert_cmpuint(new_sms_len, == ,sizeof(pdu));
    /* The handler acknowledges it, nothing has gone out yet */
    g_assert_cmpuint(fake_txs->len, == ,n);
    mtk_radio_ext_ack_incoming_sms(radio, TRUE);
    assert_tx(IMS, MTK_AIDL_IMS_REQ_ACKNOWLEDGE_LAST_INCOMING_GSM_SMS_EX,
        "b1 i0 i1");

    /* One that can't be read is refused at once */
    buf = g_byte_array_new();
    put_int32(buf, RADIO_IND_UNSOLICITED);
    put_int32(buf, 0);
    deliver(MTK_AIDL_IMS_INDICATION, MTK_AIDL_IMS_IND_NEW_SMS_EX, buf);
    g_assert_cmpint(new_sms, == ,1);
    assert_tx(IMS, MTK_AIDL_IMS_REQ_ACKNOWLEDGE_LAST_INCOMING_GSM_SMS_EX,
        "b0 i255 i1");

    mtk_radio_ext_remove_handler(radio, id);
    teardown(radio);
}

static
void
test_logged_indications(void)
{
    MtkRadioExt* radio = setup();
    const guint n = fake_txs->len;
    GByteArray* buf;

    /* Only logged: whole, cut short or empty, they never fail */
    buf = g_byte_array_new();
    put_int32(buf, RADIO_IND_UNSOLICITED);
    put_int32(buf, 1);
    put_int32(buf, 0);
    put_string(buf, "ims");
    g_assert_cmpint(deliver(MTK_AIDL_IMS_INDICATION,
        MTK_AIDL_IMS_IND_IMS_BEARER_STATE_NOTIFY, buf), == ,
        GBINDER_STATUS_OK);

    buf = g_byte_array_new();
    put_int32(buf, RADIO_IND_UNSOLICITED);
    put_int32(buf, 0);
    put_int32(buf, 200);
    put_int32(buf, 1);
    put_string(buf, "x");
    g_assert_cmpint(deliver(MTK_AIDL_IMS_INDICATION,
        MTK_AIDL_IMS_IND_SIP_REG_INFO_IND, buf), == ,GBINDER_STATUS_OK);

    buf = g_byte_array_new();
    put_int32(buf, RADIO_IND_UNSOLICITED);
    put_int32(buf, 2);
    put_int32(buf, 1);
    g_assert_cmpint(deliver(MTK_AIDL_IMS_INDICATION,
        MTK_AIDL_IMS_IND_EREGRT_INFO_IND, buf), == ,GBINDER_STATUS_OK);

    buf = g_byte_array_new();
    put_int32(buf, RADIO_IND_UNSOLICITED);
    put_string(buf, "0");
    g_assert_cmpint(deliver(MTK_AIDL_IMS_INDICATION,
        MTK_AIDL_IMS_IND_ON_XUI, buf), == ,GBINDER_STATUS_OK);

    /* Without even its type it's refused */
    buf = g_byte_array_new();
    g_assert_cmpint(deliver(MTK_AIDL_IMS_INDICATION,
        MTK_AIDL_IMS_IND_ON_XUI, buf), == ,GBINDER_STATUS_FAILED);
    g_assert_cmpuint(fake_txs->len, == ,n);
    teardown(radio);
}

static
void
test_at_command(void)
{
    MtkRadioExt* radio = setup();
    GByteArray* buf;

    g_assert(fake_at_dispatch(radio, 77, "AT+CGMR"));
    g_assert_cmpstr(fake_last_tx()->iface, == ,MODEM);
    g_assert_cmpuint(fake_last_tx()->code, == ,
        MTK_AIDL_MODEM_REQ_SEND_ATCI_REQUEST);
    g_assert_cmpstr(fake_last_tx()->args, == ,"i77 y41542b43474d52 i1");

    /* sendAtciResponse(info, byte[] data) */
    buf = g_byte_array_new();
    put_response_info(buf, RADIO_RESP_SOLICITED, 77, RADIO_ERROR_NONE);
    put_bytes(buf, "OK", 2);
    g_assert_cmpint(deliver(MTK_AIDL_ATCI_RESPONSE,
        MTK_AIDL_ATCI_RESP_SEND_ATCI_RESPONSE, buf), == ,GBINDER_STATUS_OK);
    g_assert_cmpuint(fake_atci_serial, == ,77);
    g_assert(fake_atci_ok);
    g_assert_cmpstr(fake_atci_text, == ,"OK");

    /* Any other code on that interface is a mistake */
    buf = g_byte_array_new();
    put_response_info(buf, RADIO_RESP_SOLICITED, 78, RADIO_ERROR_NONE);
    put_bytes(buf, "OK", 2);
    g_assert_cmpint(deliver(MTK_AIDL_ATCI_RESPONSE, 2, buf), == ,
        GBINDER_STATUS_FAILED);
    g_assert_cmpuint(fake_atci_serial, == ,77);
    teardown(radio);
}

static
void
test_wifi(void)
{
    MtkRadioExt* radio = setup();

    /*
     * The third value is WIFI_ENABLE_CAUSE: the RIL passes the Wi-Fi
     * state to the modem only with SEND_WIFI (4) set, so Wi-Fi on is 6
     * and off is 4, never 0. The last value is the AIDL client id.
     */
    mtk_radio_ext_set_wifi_enabled(radio, "wlan0", TRUE);
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_WIFI_ENABLED, "s'wlan0' i1 i6 i1");
    mtk_radio_ext_set_wifi_enabled(radio, "wlan0", FALSE);
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_WIFI_ENABLED, "s'wlan0' i0 i4 i1");
    teardown(radio);
}

static
void
test_wifi_hidl(void)
{
    static const char* const hidl_services[] = {
        MTK_RADIO_HIDL "/imsSlot1", NULL
    };
    MtkRadioExt* radio;

    fake_gbinder_reset();
    fake_services = hidl_services;
    radio = mtk_radio_ext_new("/dev/hwbinder", "imsSlot1");
    g_assert(radio);

    /* Same values over HIDL, where the interface has no client id */
    mtk_radio_ext_set_wifi_enabled(radio, "wlan0", TRUE);
    assert_tx(MTK_RADIO_HIDL, MTK_RADIO_REQ_SET_WIFI_ENABLED, "h'wlan0' i1 i6");
    mtk_radio_ext_set_wifi_enabled(radio, "wlan0", FALSE);
    assert_tx(MTK_RADIO_HIDL, MTK_RADIO_REQ_SET_WIFI_ENABLED, "h'wlan0' i0 i4");
    teardown(radio);
}

/*==========================================================================*
 * Wi-Fi calling
 *==========================================================================*/

static int location_requests;
static char* last_account;
static char* last_flag;
static int threshold_calls;
static gboolean last_monitor;
static gint32 last_thresholds[8];
static guint last_threshold_count;

static
void
on_location_request(
    MtkRadioExt* radio,
    const char* account_id,
    const char* broadcast_flag,
    void* user_data)
{
    location_requests++;
    g_free(last_account);
    g_free(last_flag);
    last_account = g_strdup(account_id);
    last_flag = g_strdup(broadcast_flag);
}

static
void
on_thresholds(
    MtkRadioExt* radio,
    gboolean enabled,
    const gint32* thresholds,
    guint count,
    void* user_data)
{
    threshold_calls++;
    last_monitor = enabled;
    g_assert_cmpuint(count, <= ,G_N_ELEMENTS(last_thresholds));
    memcpy(last_thresholds, thresholds, count * sizeof(thresholds[0]));
    last_threshold_count = count;
}

static
void
mwi_handlers(
    MtkRadioExt* radio,
    gulong* ids)
{
    location_requests = threshold_calls = 0;
    last_threshold_count = 0;
    ids[0] = mtk_radio_ext_add_location_request_handler(radio,
        on_location_request, NULL);
    ids[1] = mtk_radio_ext_add_rssi_thresholds_handler(radio, on_thresholds,
        NULL);
    g_assert(ids[0] && ids[1]);
    g_assert(!mtk_radio_ext_add_location_request_handler(radio, NULL, NULL));
    g_assert(!mtk_radio_ext_add_rssi_thresholds_handler(NULL, on_thresholds,
        NULL));
}

static
void
mwi_teardown(
    MtkRadioExt* radio,
    const gulong* ids)
{
    mtk_radio_ext_remove_handler(radio, ids[0]);
    mtk_radio_ext_remove_handler(radio, ids[1]);
    g_clear_pointer(&last_account, g_free);
    g_clear_pointer(&last_flag, g_free);
    teardown(radio);
}

static
MtkRadioExt*
setup_hidl(void)
{
    static const char* const hidl_services[] = {
        MTK_RADIO_HIDL "/imsSlot1", NULL
    };
    MtkRadioExt* radio;

    fake_gbinder_reset();
    fake_services = hidl_services;
    radio = mtk_radio_ext_new("/dev/hwbinder", "imsSlot1");
    g_assert(radio);
    return radio;
}

static
void
test_mwi_connect_hidl(void)
{
    MtkRadioExt* radio = setup_hidl();
    const FakeTx* tx;

    /* IMS, MTK, ATCI and then Wi-Fi calling callbacks */
    g_assert_cmpuint(fake_txs->len, == ,4);
    tx = g_ptr_array_index(fake_txs, 3);
    g_assert_cmpstr(tx->iface, == ,MTK_RADIO_HIDL);
    g_assert_cmpuint(tx->code, == ,MTK_RADIO_REQ_SET_RESPONSE_FUNCTIONS_MWI);
    g_assert_cmpstr(tx->args, == ,"o<" MTK_RADIO_MWI_RESPONSE "> o<"
        MTK_RADIO_MWI_INDICATION ">");
    g_assert(!tx->oneway);
    g_assert_cmpuint(fake_local_objects(), == ,8);
    teardown(radio);
}

static
void
test_mwi_requests(void)
{
    MtkRadioExt* radio = setup();

    /* The SSID in hex, the MAC addresses in lower case */
    mtk_radio_ext_set_wifi_associated(radio, "wlan0", TRUE, "Home",
        "34:97:F6:01:B9:FC", 1500, "A2:37:5A:4D:CD:76");
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_WIFI_ASSOCIATED, "i7 s'wlan0' s'1' "
        "s'486f6d65' s'34:97:f6:01:b9:fc' s'1500' s'a2:37:5a:4d:cd:76' s'1' "
        "i1");
    g_assert(fake_last_tx()->oneway);

    /* Not associated: no access point, but still our own address */
    mtk_radio_ext_set_wifi_associated(radio, "wlan0", FALSE, "Home",
        "34:97:F6:01:B9:FC", 1500, "A2:37:5A:4D:CD:76");
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_WIFI_ASSOCIATED, "i7 s'wlan0' s'0' "
        "s'' s'' s'0' s'a2:37:5a:4d:cd:76' s'0' i1");
    mtk_radio_ext_set_wifi_associated(radio, "wlan0", TRUE, NULL, NULL, 0,
        NULL);
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_WIFI_ASSOCIATED, "i7 s'wlan0' s'1' "
        "s'' s'' s'0' s'' s'1' i1");

    mtk_radio_ext_set_wifi_signal_level(radio, -62);
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_WIFI_SIGNAL_LEVEL, "i-62 i60 i1");
    mtk_radio_ext_set_wfc_profile(radio, WFC_PREFERENCE_WIFI_PREFERRED);
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_WFC_PROFILE, "i1 i1");

    /* The country only, and the request's own account id and flag */
    mtk_radio_ext_set_location_info(radio, "100", "0", "NL");
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_LOCATION_INFO, "i16 s'100' s'0' "
        "s'0.0' s'0.0' s'0.0' s'' s'' s'' s'' s'NL' s'' s'0' s'0.0' s'0.0' "
        "s'0.0' s'0.0' i1");
    mtk_radio_ext_set_location_info(radio, NULL, NULL, NULL);
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_LOCATION_INFO, "i16 s'0' s'0' "
        "s'0.0' s'0.0' s'0.0' s'' s'' s'' s'' s'' s'' s'0' s'0.0' s'0.0' "
        "s'0.0' s'0.0' i1");

    mtk_radio_ext_set_wifi_ip_address(radio, "wlan0", "192.168.1.244", 24,
        "192.168.1.1", 2, "192.168.1.1,9.9.9.9");
    assert_tx(IMS, MTK_AIDL_IMS_REQ_SET_WIFI_IP_ADDRESS, "i9 s'wlan0' "
        "s'192.168.1.244' s'' s'24' s'' s'192.168.1.1' s'' s'2' "
        "s'192.168.1.1,9.9.9.9' i1");

    /* Nothing to send on */
    mtk_radio_ext_set_wifi_signal_level(NULL, -62);
    mtk_radio_ext_set_wfc_profile(NULL, WFC_PREFERENCE_WIFI_ONLY);
    mtk_radio_ext_set_location_info(NULL, "0", "0", "NL");
    mtk_radio_ext_set_wifi_associated(NULL, "wlan0", FALSE, NULL, NULL, 0,
        NULL);
    g_assert_cmpuint(fake_last_tx()->code, == ,
        MTK_AIDL_IMS_REQ_SET_WIFI_IP_ADDRESS);
    teardown(radio);
}

static
void
test_mwi_requests_hidl(void)
{
    MtkRadioExt* radio = setup_hidl();

    /* The strings are the request's own (the fake checks that) */
    mtk_radio_ext_set_wifi_associated(radio, "wlan0", TRUE, "Home",
        "34:97:f6:01:b9:fc", 1500, "a2:37:5a:4d:cd:76");
    assert_tx(MTK_RADIO_HIDL, MTK_RADIO_REQ_SET_WIFI_ASSOCIATED,
        "v['wlan0','1','486f6d65','34:97:f6:01:b9:fc','1500',"
        "'a2:37:5a:4d:cd:76','1']");
    mtk_radio_ext_set_wifi_ip_address(radio, "wlan0", NULL, 0, NULL, 0, NULL);
    assert_tx(MTK_RADIO_HIDL, MTK_RADIO_REQ_SET_WIFI_IP_ADDRESS,
        "v['wlan0','','','0','','','','0','']");
    mtk_radio_ext_set_wifi_signal_level(radio, -80);
    assert_tx(MTK_RADIO_HIDL, MTK_RADIO_REQ_SET_WIFI_SIGNAL_LEVEL, "i-80 i60");
    mtk_radio_ext_set_wfc_profile(radio, WFC_PREFERENCE_CELLULAR_PREFERRED);
    assert_tx(MTK_RADIO_HIDL, MTK_RADIO_REQ_SET_WFC_PROFILE, "i2");
    mtk_radio_ext_set_location_info(radio, "1", "1", "DE");
    assert_tx(MTK_RADIO_HIDL, MTK_RADIO_REQ_SET_LOCATION_INFO,
        "v['1','1','0.0','0.0','0.0','','','','','DE','','0','0.0','0.0',"
        "'0.0','0.0']");
    teardown(radio);
}

/* An AIDL MWI indication with a String[] or an int[] */
static
int
deliver_mwi_strings(
    guint code,
    gint32 type,
    const char* const* strv)
{
    GByteArray* buf = g_byte_array_new();
    guint i, n = strv ? g_strv_length((char**)strv) : 0;

    put_int32(buf, type);
    put_int32(buf, strv ? (gint32)n : -1);
    for (i = 0; i < n; i++) {
        put_string(buf, strv[i]);
    }
    return deliver(MTK_AIDL_MWI_INDICATION, code, buf);
}

static
int
deliver_mwi_ints(
    guint code,
    gint32 type,
    const gint32* values,
    guint count)
{
    GByteArray* buf = g_byte_array_new();
    guint i;

    put_int32(buf, type);
    put_int32(buf, count);
    for (i = 0; i < count; i++) {
        put_int32(buf, values[i]);
    }
    return deliver(MTK_AIDL_MWI_INDICATION, code, buf);
}

static
void
test_mwi_indications(void)
{
    static const char* const request[] = { "100", "0", "0", "0", "0", "",
        NULL };
    static const char* const short_request[] = { "7", NULL };
    static const gint32 thresholds[] = { 1, 3, -90, -75, -85, 0 };
    static const gint32 off[] = { 0, 0 };
    static const gint32 too_many[] = { 1, 5, -90 };
    static const gint32 pdn[] = { 1, 0 };
    MtkRadioExt* radio = setup();
    gulong ids[2];
    guint n;

    mwi_handlers(radio, ids);
    n = fake_txs->len;

    /* The modem asks where we are, and wants it acknowledged */
    g_assert_cmpint(deliver_mwi_strings(MTK_AIDL_MWI_IND_ON_LOCATION_REQUEST,
        RADIO_IND_ACK_EXP, request), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(location_requests, == ,1);
    g_assert_cmpstr(last_account, == ,"100");
    g_assert_cmpstr(last_flag, == ,"0");
    g_assert_cmpuint(fake_txs->len, == ,n + 1);
    g_assert_cmpstr(fake_last_tx()->iface, == ,IMS);
    g_assert_cmpuint(fake_last_tx()->code, == ,
        MTK_AIDL_IMS_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK);

    /* Whatever is missing is "0" */
    deliver_mwi_strings(MTK_AIDL_MWI_IND_ON_LOCATION_REQUEST,
        RADIO_IND_UNSOLICITED, short_request);
    g_assert_cmpint(location_requests, == ,2);
    g_assert_cmpstr(last_account, == ,"7");
    g_assert_cmpstr(last_flag, == ,"0");
    deliver_mwi_strings(MTK_AIDL_MWI_IND_ON_LOCATION_REQUEST,
        RADIO_IND_UNSOLICITED, NULL);
    g_assert_cmpint(location_requests, == ,3);
    g_assert_cmpstr(last_account, == ,"0");
    g_assert_cmpuint(fake_txs->len, == ,n + 1);

    /* Levels: on, three of them, and a value after them that isn't one */
    deliver_mwi_ints(MTK_AIDL_MWI_IND_ON_WIFI_MONITORING_THRESHOULD_CHANGED,
        RADIO_IND_UNSOLICITED, thresholds, G_N_ELEMENTS(thresholds));
    g_assert_cmpint(threshold_calls, == ,1);
    g_assert(last_monitor);
    g_assert_cmpuint(last_threshold_count, == ,3);
    g_assert_cmpint(last_thresholds[0], == ,-90);
    g_assert_cmpint(last_thresholds[1], == ,-75);
    g_assert_cmpint(last_thresholds[2], == ,-85);
    deliver_mwi_ints(MTK_AIDL_MWI_IND_ON_WIFI_MONITORING_THRESHOULD_CHANGED,
        RADIO_IND_UNSOLICITED, off, G_N_ELEMENTS(off));
    g_assert_cmpint(threshold_calls, == ,2);
    g_assert(!last_monitor);
    g_assert_cmpuint(last_threshold_count, == ,0);

    /* More levels than there are, or none at all: ignored */
    deliver_mwi_ints(MTK_AIDL_MWI_IND_ON_WIFI_MONITORING_THRESHOULD_CHANGED,
        RADIO_IND_UNSOLICITED, too_many, G_N_ELEMENTS(too_many));
    deliver_mwi_ints(MTK_AIDL_MWI_IND_ON_WIFI_MONITORING_THRESHOULD_CHANGED,
        RADIO_IND_UNSOLICITED, too_many, 1);
    g_assert_cmpint(threshold_calls, == ,2);

    /* The others are only logged; whatever comes, it's never refused */
    g_assert_cmpint(deliver_mwi_ints(MTK_AIDL_MWI_IND_ON_WFC_PDN_STATE_CHANGED,
        RADIO_IND_UNSOLICITED, pdn, G_N_ELEMENTS(pdn)), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(deliver_mwi_strings(MTK_AIDL_MWI_IND_ON_WIFI_ROVEOUT,
        RADIO_IND_UNSOLICITED, request), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(deliver_mwi_ints(99, RADIO_IND_UNSOLICITED, pdn,
        G_N_ELEMENTS(pdn)), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(location_requests, == ,3);
    g_assert_cmpint(threshold_calls, == ,2);
    g_assert_cmpuint(fake_txs->len, == ,n + 1);

    /* A response that wants acknowledging, on the IMS interface */
    respond(MTK_AIDL_MWI_RESPONSE, 1, RADIO_RESP_SOLICITED_ACK_EXP, 1234,
        RADIO_ERROR_NONE);
    g_assert_cmpuint(fake_txs->len, == ,n + 2);
    g_assert_cmpstr(fake_last_tx()->iface, == ,IMS);
    g_assert_cmpuint(fake_last_tx()->code, == ,
        MTK_AIDL_IMS_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK);
    mwi_teardown(radio, ids);
}

/* A HIDL MWI indication, in the fake's layout */
static
int
deliver_hidl(
    guint code,
    GByteArray* buf)
{
    return deliver(MTK_RADIO_MWI_INDICATION, code, buf);
}

static
GByteArray*
hidl_strings(
    gint32 type,
    const char* const* strv)
{
    GByteArray* buf = g_byte_array_new();
    guint i, n = g_strv_length((char**)strv);

    put_int32(buf, type);
    put_int32(buf, n);
    for (i = 0; i < n; i++) {
        g_byte_array_append(buf, (const guint8*)strv[i], strlen(strv[i]) + 1);
    }
    return buf;
}

static
GByteArray*
hidl_ints(
    gint32 type,
    const gint32* values,
    guint count)
{
    GByteArray* buf = g_byte_array_new();
    guint i;

    put_int32(buf, type);
    put_int32(buf, count);
    for (i = 0; i < count; i++) {
        put_int32(buf, values[i]);
    }
    return buf;
}

static
void
test_mwi_indications_hidl(void)
{
    static const char* const request[] = { "100", "1", "0", "0", "0", "",
        NULL };
    static const gint32 thresholds[] = { 1, 3, -90, -75, -85, 0 };
    MtkRadioExt* radio = setup_hidl();
    GByteArray* empty;
    gulong ids[2];
    guint n;

    mwi_handlers(radio, ids);
    n = fake_txs->len;

    /* Other codes than over AIDL: location 6, levels 1 */
    g_assert_cmpint(deliver_hidl(MTK_RADIO_MWI_IND_ON_LOCATION_REQUEST,
        hidl_strings(RADIO_IND_ACK_EXP, request)), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(location_requests, == ,1);
    g_assert_cmpstr(last_account, == ,"100");
    g_assert_cmpstr(last_flag, == ,"1");
    g_assert_cmpuint(fake_txs->len, == ,n + 1);
    g_assert_cmpstr(fake_last_tx()->iface, == ,MTK_RADIO_HIDL);
    g_assert_cmpuint(fake_last_tx()->code, == ,
        MTK_RADIO_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK);

    g_assert_cmpint(deliver_hidl(
        MTK_RADIO_MWI_IND_ON_WIFI_MONITORING_THRESHOULD_CHANGED,
        hidl_ints(RADIO_IND_UNSOLICITED, thresholds,
        G_N_ELEMENTS(thresholds))), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(threshold_calls, == ,1);
    g_assert(last_monitor);
    g_assert_cmpuint(last_threshold_count, == ,3);
    g_assert_cmpint(last_thresholds[1], == ,-75);

    /* What can't be read is no request: the account id is "0" */
    empty = g_byte_array_new();
    put_int32(empty, RADIO_IND_UNSOLICITED);
    g_assert_cmpint(deliver_hidl(MTK_RADIO_MWI_IND_ON_LOCATION_REQUEST,
        empty), == ,GBINDER_STATUS_OK);
    g_assert_cmpint(location_requests, == ,2);
    g_assert_cmpstr(last_account, == ,"0");
    empty = g_byte_array_new();
    put_int32(empty, RADIO_IND_UNSOLICITED);
    g_assert_cmpint(deliver_hidl(
        MTK_RADIO_MWI_IND_ON_WIFI_MONITORING_THRESHOULD_CHANGED, empty), == ,
        GBINDER_STATUS_OK);
    g_assert_cmpint(threshold_calls, == ,1);

    /* Without even a type, or with a code we don't know: refused */
    g_assert_cmpint(deliver_hidl(MTK_RADIO_MWI_IND_ON_LOCATION_REQUEST,
        g_byte_array_new()), == ,GBINDER_STATUS_FAILED);
    g_assert_cmpint(deliver_hidl(99, hidl_ints(RADIO_IND_ACK_EXP, NULL, 0)),
        == ,GBINDER_STATUS_FAILED);
    g_assert_cmpint(location_requests, == ,2);
    g_assert_cmpuint(fake_txs->len, == ,n + 1);
    mwi_teardown(radio, ids);
}

int
main(
    int argc,
    char* argv[])
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/radio_ext/connect", test_connect);
    g_test_add_func("/radio_ext/connect_partly", test_connect_partly);
    g_test_add_func("/radio_ext/set_enabled", test_set_enabled);
    g_test_add_func("/radio_ext/submit_failure", test_submit_failure);
    g_test_add_func("/radio_ext/bad_response", test_bad_response);
    g_test_add_func("/radio_ext/response_ack", test_response_ack);
    g_test_add_func("/radio_ext/sms_send", test_sms_send);
    g_test_add_func("/radio_ext/sms_no_answer", test_sms_no_answer);
    g_test_add_func("/radio_ext/incoming_call", test_incoming_call);
    g_test_add_func("/radio_ext/call_info", test_call_info);
    g_test_add_func("/radio_ext/new_sms", test_new_sms);
    g_test_add_func("/radio_ext/logged_indications",
        test_logged_indications);
    g_test_add_func("/radio_ext/at_command", test_at_command);
    g_test_add_func("/radio_ext/wifi", test_wifi);
    g_test_add_func("/radio_ext/wifi_hidl", test_wifi_hidl);
    g_test_add_func("/radio_ext/mwi_connect_hidl", test_mwi_connect_hidl);
    g_test_add_func("/radio_ext/mwi_requests", test_mwi_requests);
    g_test_add_func("/radio_ext/mwi_requests_hidl", test_mwi_requests_hidl);
    g_test_add_func("/radio_ext/mwi_indications", test_mwi_indications);
    g_test_add_func("/radio_ext/mwi_indications_hidl",
        test_mwi_indications_hidl);
    fake_gbinder_reset();
    return g_test_run();
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
