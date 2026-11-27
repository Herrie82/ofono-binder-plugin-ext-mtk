/*
 *  oFono - Open Source Telephony - binder based adaptation MTK plugin
 *
 *  Copyright (C) 2022 Jolla Ltd.
 *  Copyright (C) 2024 TheKit <thekit@disroot.org>
 *  Copyright (C) 2024 Furi Labs
 *  Copyright (C) 2024 Bardia Moshiri <bardia@furilabs.com>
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

#include <glib-object.h>

#include "mtk_radio_ext.h"
#include "mtk_radio_ext_types.h"
#include "mtk_aidl.h"
#include "binder_util.h"
#include "dbus_ext.h"
#include "mtk_util.h"

#include <ofono/log.h>
#include <ofono/misc.h>

#include <gbinder.h>
#include <radio_types.h>

#include <gutil_idlepool.h>
#include <gutil_log.h>
#include <gutil_macros.h>

/* Long enough for an SMS to go out over a slow IMS connection */
/* The unit tests shorten it */
#ifndef MTK_RADIO_REQUEST_TIMEOUT_SEC
#  define MTK_RADIO_REQUEST_TIMEOUT_SEC (60)
#endif

typedef GObjectClass MtkRadioExtClass;
/*
 * Over HIDL everything goes through IMtkRadioEx (client). Over AIDL, client
 * is IMtkRadioExIms, voice_client IMtkRadioExVoice and modem_client
 * IMtkRadioExModem; mtk_response and mtk_indication are then the voice
 * ones, and everything is read and written in the AIDL layout.
 */
typedef struct mtk_radio_ext {
    GObject parent;
    char* slot;
    gboolean aidl;
    GBinderClient* client;
    GBinderClient* voice_client;
    GBinderClient* modem_client;
    DBusExt* dbus;
    GBinderLocalObject* ims_response;
    GBinderLocalObject* ims_indication;
    GBinderLocalObject* mtk_response;
    GBinderLocalObject* mtk_indication;
    GBinderLocalObject* atci_response;
    GBinderLocalObject* atci_indication;
    GBinderLocalObject* mwi_response;
    GBinderLocalObject* mwi_indication;
    GUtilIdlePool* pool;
    GHashTable* requests;
} MtkRadioExt;

#define MTK_AIDL(self) ((self) && (self)->aidl)

GType mtk_radio_ext_get_type() G_GNUC_INTERNAL;
G_DEFINE_TYPE(MtkRadioExt, mtk_radio_ext, G_TYPE_OBJECT)

#define THIS_TYPE mtk_radio_ext_get_type()
#define THIS(obj) G_TYPE_CHECK_INSTANCE_CAST(obj, THIS_TYPE, MtkRadioExt)
#define PARENT_CLASS mtk_radio_ext_parent_class
#define KEY(serial) GUINT_TO_POINTER(serial)

/* What the RIL takes for "the SNR is not known" (MtkRadioExImpl) */
#define MTK_WIFI_SNR_UNKNOWN 60

enum mtk_radio_ext_signal {
    SIGNAL_IMS_REG_STATUS_CHANGED,
    SIGNAL_IMS_REGISTRATION_INFO_CHANGED,
    SIGNAL_CALL_INFO,
    SIGNAL_SMS_STATUS_REPORT,
    SIGNAL_NEW_SMS,
    SIGNAL_LOCATION_REQUEST,
    SIGNAL_RSSI_THRESHOLDS,
    SIGNAL_COUNT
};

#define SIGNAL_IMS_REG_STATUS_CHANGED_NAME        "mtk-radio-ext-ims-reg-status-changed"
#define SIGNAL_IMS_REGISTRATION_INFO_CHANGED_NAME "mtk-radio-ext-ims-registration-info-changed"
#define SIGNAL_CALL_INFO_NAME                     "mtk-radio-ext-call-info"
#define SIGNAL_SMS_STATUS_REPORT_NAME             "mtk-radio-ext-sms-status-report"
#define SIGNAL_NEW_SMS_NAME                       "mtk-radio-ext-new-sms"
#define SIGNAL_LOCATION_REQUEST_NAME              "mtk-radio-ext-location-request"
#define SIGNAL_RSSI_THRESHOLDS_NAME               "mtk-radio-ext-rssi-thresholds"

static guint mtk_radio_ext_signals[SIGNAL_COUNT] = { 0 };

typedef struct mtk_radio_ext_request MtkRadioExtRequest;

typedef void (*MtkRadioExtArgWriteFunc)(
    GBinderWriter* args,
    va_list va);

typedef void (*MtkRadioExtRequestHandlerFunc)(
    MtkRadioExtRequest* req,
    const RadioResponseInfo* info,
    const GBinderReader* args);

/* An AIDL response's arguments, what follows its RadioResponseInfo */
typedef void (*MtkRadioExtAidlHandlerFunc)(
    MtkRadioExtRequest* req,
    const RadioResponseInfo* info,
    MtkAidlParcel* args);

typedef void (*MtkRadioExtResultFunc)(
    MtkRadioExt* radio,
    int result,
    void* user_data);

struct mtk_radio_ext_request {
    guint id;  /* request id */
    gulong tx; /* binder transaction id */
    guint timeout_id;
    gboolean timed_out; /* sent, but nothing came back */
    MtkRadioExt* radio;
    GBinderClient* client; /* what it went out on */
    gint32 response_code;
    MtkRadioExtRequestHandlerFunc handle_response;
    MtkRadioExtAidlHandlerFunc handle_aidl_response; /* may be NULL */
    void (*fail)(MtkRadioExtRequest* req);
    void (*free)(MtkRadioExtRequest* req);
    GDestroyNotify destroy;
    void* user_data;
};

typedef struct mtk_radio_ext_result_request {
    MtkRadioExtRequest base;
    MtkRadioExtResultFunc complete;
} MtkRadioExtResultRequest;

typedef struct mtk_radio_ext_sms_result_request {
    MtkRadioExtRequest base;
    MtkRadioExtSmsResultFunc complete;
} MtkRadioExtSmsResultRequest;

static GLogModule mtk_radio_ext_binder_log_module = {
    .max_level = GLOG_LEVEL_VERBOSE,
    .level = GLOG_LEVEL_VERBOSE,
    .flags = GLOG_FLAG_HIDE_NAME
};

static GLogModule mtk_radio_ext_binder_dump_module = {
    .parent = &mtk_radio_ext_binder_log_module,
    .max_level = GLOG_LEVEL_VERBOSE,
    .level = GLOG_LEVEL_INHERIT,
    .flags = GLOG_FLAG_HIDE_NAME
};

static
void
mtk_radio_ext_log_notify(
    struct ofono_debug_desc* desc)
{
    mtk_radio_ext_binder_log_module.level = (desc->flags &
        OFONO_DEBUG_FLAG_PRINT) ? GLOG_LEVEL_VERBOSE : GLOG_LEVEL_INHERIT;
}

static
void
mtk_radio_ext_dump_notify(
    struct ofono_debug_desc* desc)
{
    mtk_radio_ext_binder_dump_module.level = (desc->flags &
        OFONO_DEBUG_FLAG_PRINT) ? GLOG_LEVEL_VERBOSE : GLOG_LEVEL_INHERIT;
}

static struct ofono_debug_desc logger_trace OFONO_DEBUG_ATTR = {
    .name = "mtk_binder_trace",
    .flags = OFONO_DEBUG_FLAG_DEFAULT | OFONO_DEBUG_FLAG_HIDE_NAME,
    .notify = mtk_radio_ext_log_notify
};

static struct ofono_debug_desc logger_dump OFONO_DEBUG_ATTR = {
    .name = "mtk_binder_dump",
    .flags = OFONO_DEBUG_FLAG_DEFAULT | OFONO_DEBUG_FLAG_HIDE_NAME,
    .notify = mtk_radio_ext_dump_notify
};

static
guint
mtk_radio_ext_new_req_id()
{
    static guint last_id = 0;
    // start from 1
    return ++last_id;
}

static const char*
mtk_radio_ext_req_name(
    guint32 req)
{
    switch (req) {
#define MTK_RADIO_REQ_(req, resp, name, NAME) \
        case MTK_RADIO_REQ_##NAME: return #name;
    MTK_RADIO_EXT_IMS_CALL_3_0(MTK_RADIO_REQ_)
#undef MTK_RADIO_REQ_
    case MTK_RADIO_REQ_SET_RESPONSE_FUNCTIONS_MWI:
        return "setResponseFunctionsMwi";
    case MTK_RADIO_REQ_SET_WFC_PROFILE:
        return "setWfcProfile";
    case MTK_RADIO_REQ_SET_WIFI_ASSOCIATED:
        return "setWifiAssociated";
    case MTK_RADIO_REQ_SET_WIFI_SIGNAL_LEVEL:
        return "setWifiSignalLevel";
    case MTK_RADIO_REQ_SET_LOCATION_INFO:
        return "setLocationInfo";
    }
    return NULL;
}

static const char*
mtk_radio_ext_resp_name(
    guint32 resp)
{
    switch (resp) {
#define IMS_RADIO_RESP_(req, resp, name, NAME) \
        case IMS_RADIO_RESP_##NAME: return #name;
    MTK_RADIO_EXT_IMS_CALL_3_0(IMS_RADIO_RESP_)
#undef IMS_RADIO_RESP_
    }
    return NULL;
}

static const char*
mtk_radio_ext_ind_name(
    guint32 ind)
{
    switch (ind) {
#define IMS_RADIO_IND_(code, name, NAME) \
        case IMS_RADIO_IND_##NAME: return #name;
    IMS_RADIO_INDICATION_3_0(IMS_RADIO_IND_)
#undef IMS_RADIO_IND_
    }
    return NULL;
}

/* Names of what we send over AIDL, by the client it goes out on */
static const char*
mtk_radio_ext_aidl_req_name(
    MtkRadioExt* self,
    GBinderClient* client,
    guint32 req)
{
    if (client == self->client) {
        switch (req) {
        case MTK_AIDL_IMS_REQ_ACKNOWLEDGE_LAST_INCOMING_GSM_SMS_EX:
            return "acknowledgeLastIncomingGsmSmsEx";
        case MTK_AIDL_IMS_REQ_SET_IMS_REGISTRATION_REPORT:
            return "setImsRegistrationReport";
        case MTK_AIDL_IMS_REQ_SET_IMS_CFG_FEATURE_VALUE:
            return "setImsCfgFeatureValue";
        case MTK_AIDL_IMS_REQ_SET_IMS_CFG:
            return "setImscfg";
        case MTK_AIDL_IMS_REQ_SET_WIFI_ENABLED:
            return "setWifiEnabled";
        case MTK_AIDL_IMS_REQ_SET_WIFI_IP_ADDRESS:
            return "setWifiIpAddress";
        case MTK_AIDL_IMS_REQ_SET_WFC_PROFILE:
            return "setWfcProfile";
        case MTK_AIDL_IMS_REQ_SET_LOCATION_INFO:
            return "setLocationInfo";
        case MTK_AIDL_IMS_REQ_SET_WIFI_ASSOCIATED:
            return "setWifiAssociated";
        case MTK_AIDL_IMS_REQ_SET_WIFI_SIGNAL_LEVEL:
            return "setWifiSignalLevel";
        case MTK_AIDL_IMS_REQ_SET_RESPONSE_FUNCTIONS_MWI:
            return "setResponseFunctionsMwi";
        case MTK_AIDL_IMS_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK:
            return "responseAcknowledgementMtk";
        case MTK_AIDL_IMS_REQ_SET_RESPONSE_FUNCTIONS_MTK:
            return "setResponseFunctionsMtk";
        }
    } else if (client == self->voice_client) {
        switch (req) {
        case MTK_AIDL_VOICE_REQ_HANGUP_ALL:
            return "hangupAll";
        case MTK_AIDL_VOICE_REQ_SET_CALL_INDICATION:
            return "setCallIndication";
        case MTK_AIDL_VOICE_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK:
            return "responseAcknowledgementMtk";
        case MTK_AIDL_VOICE_REQ_SET_RESPONSE_FUNCTIONS_MTK_IMS:
            return "setResponseFunctionsMtkIms";
        }
    } else if (client == self->modem_client) {
        switch (req) {
        case MTK_AIDL_MODEM_REQ_SEND_ATCI_REQUEST:
            return "sendAtciRequest";
        case MTK_AIDL_MODEM_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK:
            return "responseAcknowledgementMtk";
        case MTK_AIDL_MODEM_REQ_SET_RESPONSE_FUNCTIONS_FOR_ATCI:
            return "setResponseFunctionsForAtci";
        }
    }
    return NULL;
}

static
void
mtk_radio_ext_log_req(
    MtkRadioExt* self,
    GBinderClient* client,
    guint32 code,
    guint32 serial)
{
    static const GLogModule* log = &mtk_radio_ext_binder_log_module;
    const int level = GLOG_LEVEL_INHERIT;
    const char* name;

    if (!gutil_log_enabled(log, level))
        return;

    name = self->aidl ? mtk_radio_ext_aidl_req_name(self, client, code) :
        mtk_radio_ext_req_name(code);

    if (serial) {
        gutil_log(log, level, "%s< [%08x] %u %s",
            self->slot, serial, code, name ? name : "???");
    } else {
        gutil_log(log, level, "%s< %u %s",
            self->slot, code, name ? name : "???");
    }
}

void
mtk_radio_ext_log_resp(
    MtkRadioExt* self,
    guint32 code,
    guint32 serial)
{
    static const GLogModule* log = &mtk_radio_ext_binder_log_module;
    const int level = GLOG_LEVEL_INHERIT;
    const char* name;

    if (!gutil_log_enabled(log, level))
        return;

    name = mtk_radio_ext_resp_name(code);

    gutil_log(log, level, "%s> [%08x] %u %s",
        self->slot, serial, code, name ? name : "???");
}

static
void
mtk_radio_ext_log_ind(
    MtkRadioExt* self,
    guint32 code)
{
    static const GLogModule* log = &mtk_radio_ext_binder_log_module;
    const int level = GLOG_LEVEL_INHERIT;
    const char* name;

    if (!gutil_log_enabled(log, level))
        return;

    name = mtk_radio_ext_ind_name(code);

    gutil_log(log, level, "%s > %u %s", self->slot, code,
        name ? name : "???");
}

static
void
mtk_radio_ext_dump_data(
    const GBinderReader* reader)
{
    static const GLogModule* log = &mtk_radio_ext_binder_dump_module;
    const int level = GLOG_LEVEL_INHERIT;
    gsize size;
    const guint8* data;

    if (!gutil_log_enabled(log, level))
        return;

    data = gbinder_reader_get_data(reader, &size);
    gutil_log_dump(log, level, "  ",  data, size);
}

static
void
mtk_radio_ext_dump_request(
    GBinderLocalRequest* args)
{
    static const GLogModule* log = &mtk_radio_ext_binder_dump_module;
    const int level = GLOG_LEVEL_INHERIT;
    GBinderWriter writer;
    const guint8* data;
    gsize size;

    if (!gutil_log_enabled(log, level))
        return;

    /* Use writer API to fetch the raw data */
    gbinder_local_request_init_writer(args, &writer);
    data = gbinder_writer_get_data(&writer, &size);
    gutil_log_dump(log, level, "  ", data, size);
}

static
gulong
mtk_radio_ext_call2(
    MtkRadioExt* self,
    GBinderClient* client,
    gint32 code,
    gint32 serial,
    GBinderLocalRequest* req,
    GBinderClientReplyFunc reply,
    GDestroyNotify destroy,
    void* user_data)
{
    mtk_radio_ext_log_req(self, client, code, serial);
    mtk_radio_ext_dump_request(req);

    return gbinder_client_transact(client, code,
        GBINDER_TX_FLAG_ONEWAY, req, reply, destroy, user_data);
}

static
gulong
mtk_radio_ext_call(
    MtkRadioExt* self,
    gint32 code,
    gint32 serial,
    GBinderLocalRequest* req,
    GBinderClientReplyFunc reply,
    GDestroyNotify destroy,
    void* user_data)
{
    return mtk_radio_ext_call2(self, self->client, code, serial, req,
        reply, destroy, user_data);
}

/* The end of every AIDL request: who's asking, as MediaTek's own IMS does */
static
void
mtk_radio_ext_aidl_end(
    GBinderWriter* writer)
{
    gbinder_writer_append_int32(writer, MTK_AIDL_CLIENT_ID);
}

/* A String[], the way android.os.Parcel writes it */
static
void
mtk_radio_ext_aidl_append_strings(
    GBinderWriter* writer,
    const char* const* strings,
    guint count)
{
    guint i;

    gbinder_writer_append_int32(writer, count);
    for (i = 0; i < count; i++) {
        gbinder_writer_append_string16(writer, strings[i]);
    }
}

#define MAYBE_HIDL_STRING(hstr) ((hstr).data.str ? (hstr).data.str : "")

/*
 * gbinder_reader_read_hidl_struct() only checks the outer buffer. Make sure
 * that the strings it points to are in the transaction and NUL terminated.
 */
static
gboolean
mtk_radio_ext_hidl_strings_valid(
    GBinderReader* reader,
    const GBinderHidlString* const* strings,
    guint count)
{
    GPtrArray* buffers = g_ptr_array_new_with_free_func((GDestroyNotify)
        gbinder_buffer_free);
    GBinderBuffer* buf;
    gboolean valid = TRUE;
    guint i, k;

    while ((buf = gbinder_reader_read_buffer(reader)) != NULL) {
        g_ptr_array_add(buffers, buf);
    }

    for (i = 0; i < count && valid; i++) {
        const GBinderHidlString* s = strings[i];

        if (s->data.str) {
            const gsize addr = (gsize)s->data.str;

            valid = FALSE;
            for (k = 0; k < buffers->len && !valid; k++) {
                const GBinderBuffer* b = g_ptr_array_index(buffers, k);
                const gsize start = (gsize)b->data;

                valid = addr >= start && addr - start < b->size &&
                    s->len < b->size - (addr - start) &&
                    !s->data.str[s->len];
            }
        }
    }

    g_ptr_array_free(buffers, TRUE);
    return valid;
}

static
const IncomingCallNotification*
mtk_radio_ext_read_incoming_call_notification(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    const IncomingCallNotification* notification;

    gbinder_reader_copy(&reader, args);
    notification = gbinder_reader_read_hidl_struct(&reader, IncomingCallNotification);
    if (notification) {
        const GBinderHidlString* strings[] = {
            &notification->callId, &notification->number,
            &notification->type, &notification->callMode,
            &notification->seqNo, &notification->redirectNumber,
            &notification->toNumber
        };

        if (!mtk_radio_ext_hidl_strings_valid(&reader, strings,
            G_N_ELEMENTS(strings))) {
            ofono_warn("%s: malformed IncomingCallNotification", self->slot);
            return NULL;
        }
        DBG("%s: IncomingCallNotification callId:%s number:%s type:%s\n"
            "callMode:%s seqNo:%s redirectNumber:%s toNumber:%s",
            self->slot,
            MAYBE_HIDL_STRING(notification->callId),
            MAYBE_HIDL_STRING(notification->number),
            MAYBE_HIDL_STRING(notification->type),
            MAYBE_HIDL_STRING(notification->callMode),
            MAYBE_HIDL_STRING(notification->seqNo),
            MAYBE_HIDL_STRING(notification->redirectNumber),
            MAYBE_HIDL_STRING(notification->toNumber));
        return notification;
    } else {
        DBG("%s: failed to parse IncomingCallNotification", self->slot);
        return NULL;
    }
}

static
void
mtk_radio_ext_handle_incoming_call_indication(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    /* incomingCallIndication(RadioIndicationType type, IncomingCallNotification inCallNotify) */
    const IncomingCallNotification* notification =
        mtk_radio_ext_read_incoming_call_notification(self, args);

    if (notification) {
        /* Allow incoming call via setCallIndication */
        /* setCallIndication(int32_t serial, int32_t mode, int32_t callId, int32_t seqNumber, int32_t cause) */
        const guint code = MTK_RADIO_REQ_SET_CALL_INDICATION;
        GBinderClient* client = self->client;
        GBinderLocalRequest* req = gbinder_client_new_request2(client, code);
        GBinderWriter writer;
        guint serial = mtk_radio_ext_new_req_id();

        gbinder_local_request_init_writer(req, &writer);
        gbinder_writer_append_int32(&writer, serial); /* serial */
        gbinder_writer_append_int32(&writer, IMS_ALLOW_INCOMING_CALL_INDICATION); /* mode */
        gbinder_writer_append_int32(&writer, atoi(MAYBE_HIDL_STRING(notification->callId))); /* callId */
        gbinder_writer_append_int32(&writer, atoi(MAYBE_HIDL_STRING(notification->seqNo))); /* seqNumber */
        gbinder_writer_append_int32(&writer, -1); /* cause = unknown? */

        mtk_radio_ext_call(self, code, serial, req, NULL, NULL, NULL);
        gbinder_local_request_unref(req);
    }
}

static
void
mtk_radio_ext_handle_call_info_indication(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    /* callInfoIndication(RadioIndicationType type, vec<string> data) */
    GBinderReader reader;
    char** data;
    MtkUtilCallInfo info;

    gbinder_reader_copy(&reader, args);
    data = gbinder_reader_read_hidl_string_vec(&reader);

    /* other values seem to be hardcoded sender side and irrelevant for us */
    if (mtk_util_parse_call_info(data, &info)) {
        DBG("%s: callInfoIndication callId:%u msgType:%u callMode:%u number:%s",
            self->slot, info.call_id, info.msg_type, info.call_mode,
            info.number);

        g_signal_emit(self, mtk_radio_ext_signals[SIGNAL_CALL_INFO],
                      0, info.call_id, info.msg_type, info.call_mode,
                      info.number);
    } else {
        DBG("%s: failed to parse callInfoIndication data", self->slot);
    }
    g_strfreev(data);
}

static
const ImsRegStatusInfo*
mtk_radio_ext_read_ims_reg_status_info(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    const ImsRegStatusInfo* info;

    gbinder_reader_copy(&reader, args);
    info = gbinder_reader_read_hidl_struct(&reader, ImsRegStatusInfo);
    if (info) {
        DBG("%s: ImsRegStatusInfo report_type:%d account_id:%d"
            " expire_time:%d error_code:%d\n"
            " uri:%s error_msg:%s",
            self->slot,
            info->report_type,
            info->account_id,
            info->expire_time,
            info->error_code,
            MAYBE_HIDL_STRING(info->uri),
            MAYBE_HIDL_STRING(info->error_msg));
        return info;
    } else {
        DBG("%s: failed to parse ImsRegStatusInfo", self->slot);
        return NULL;
    }
}

static
void
mtk_radio_ext_handle_ims_reg_status_report(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    /* imsRegStatusReport(RadioIndicationType type, ImsRegStatusInfo report) */
    const ImsRegStatusInfo* info =
        mtk_radio_ext_read_ims_reg_status_info(self, args);

    if (info) {
        g_signal_emit(self, mtk_radio_ext_signals[SIGNAL_IMS_REG_STATUS_CHANGED],
                      0, info->report_type);
    }
}

static
void
mtk_radio_ext_handle_ims_registration_info(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    gbinder_reader_copy(&reader, args);
    int register_state = 0, capability = 0;

    /* imsRegistrationInfo(RadioIndicationType type, int32_t registerState, int32_t capability) */
    gbinder_reader_copy(&reader, args);
    gbinder_reader_read_int32(&reader, &register_state);
    gbinder_reader_read_int32(&reader, &capability);

    DBG("%s: IMS Registration info (imsRegistrationInfo): register state: %d, capability: %d",
        self->slot, register_state, capability);

    g_signal_emit(self, mtk_radio_ext_signals[SIGNAL_IMS_REGISTRATION_INFO_CHANGED],
                    0, register_state, capability);
}

static
void
mtk_radio_ext_handle_ims_bearer_init(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    /* imsBearerInit(RadioIndicationType type) */
    DBG("%s: IMS Bearer successfully initialized (imsBearerInit)", self->slot);
}

static
void
mtk_radio_ext_handle_speech_codec_info_indication(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    int info = 0;

    /* speechCodecInfoIndication(RadioIndicationType type, int32_t info) */
    gbinder_reader_copy(&reader, args);
    gbinder_reader_read_int32(&reader, &info);

    DBG("%s: Speech codec info (speechCodecInfoIndication): %d", self->slot, info);
}

static
void
mtk_radio_ext_handle_ims_cfg_feature_changed(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    int phone_id = 0, feature_id = 0, value = 0;

    /* imsCfgFeatureChanged(RadioIndicationType type, int32_t phoneId, int32_t featureId, int32_t value) */
    gbinder_reader_copy(&reader, args);
    gbinder_reader_read_int32(&reader, &phone_id);
    gbinder_reader_read_int32(&reader, &feature_id);
    gbinder_reader_read_int32(&reader, &value);

    DBG("%s: IMS Feature changed (imsCfgFeatureChanged): phone id: %d, feature id: %d, value: %d",
        self->slot, phone_id, feature_id, value);
}

static
void
mtk_radio_ext_handle_ims_cfg_config_changed(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    int phone_id = 0;

    /* imsCfgConfigChanged(RadioIndicationType type, int32_t phoneId, string configId, string value) */
    gbinder_reader_copy(&reader, args);
    gbinder_reader_read_int32(&reader, &phone_id);
    const char* config_id = gbinder_reader_read_hidl_string_c(&reader);
    const char* value = gbinder_reader_read_hidl_string_c(&reader);

    DBG("%s: IMS Config changed (imsCfgConfigChanged): phone id: %d, config id: %s, value: %s",
        self->slot, phone_id, config_id, value);
}

static
void
mtk_radio_ext_handle_ims_cfg_config_loaded(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    /* imsCfgConfigLoaded(RadioIndicationType type) */
    DBG("%s: IMS Config loaded (imsCfgConfigLoaded)", self->slot);
}

static
void
mtk_radio_ext_handle_ims_cfg_dynamic_ims_switch_complete(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    /* imsCfgDynamicImsSwitchComplete(RadioIndicationType type) */
    DBG("%s: IMS dynamic configuration switch completed (imsCfgDynamicImsSwitchComplete)", self->slot);
}

static
void
mtk_radio_ext_handle_sip_reg_info_ind(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    int account_id = 0, response_code = 0;
    char** data;

    /* sipRegInfoInd(RadioIndicationType type, int32_t account_id, int32_t response_code, vec<string> info) */
    gbinder_reader_copy(&reader, args);
    gbinder_reader_read_int32(&reader, &account_id);
    gbinder_reader_read_int32(&reader, &response_code);
    data = gbinder_reader_read_hidl_string_vec(&reader);

    if (data && g_strv_length(data) >= 4) {
        /* 1. direction
         * 2. SIP_msg_type
         * 3. method
         * 4. reason_phrase
         * 5. warn_text */

        char* direction = data[0];
        char* msg_type = data[1];
        char* method = data[2];
        char* reason_phrase = data[3];
        char* warn_text = data[4] ? data[4] : "";

        DBG("%s: SIP Registration info indication (sipRegInfoInd):"
            " account id: %d, response code: %d, direction: %s, msg type: %s, method: %s, reason phrase: %s, warn text: %s",
            self->slot, account_id, response_code, direction, msg_type, method, reason_phrase, warn_text);
    } else {
        DBG("%s: failed to parse sipRegInfoInd data", self->slot);
    }
    g_strfreev(data);
}

static
void
mtk_radio_ext_handle_ims_reg_info_ind(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    gsize count = 0;
    const int32_t *data;

    /* imsRegInfoInd(RadioIndicationType type, vec<int32_t> info) */
    gbinder_reader_copy(&reader, args);
    data = gbinder_reader_read_hidl_vec1(&reader, &count, sizeof(int32_t));

    if (data && count >= 7) {
        /* 1. reg_state
         * 2. reg_type
         * 3. ext_info
         * 4. dereg_cause
         * 5. ims_retry
         * 6. rat
         * 7. sip_uri_type */
        int reg_state = 0, reg_type = 0, ext_info = 0, dereg_cause = 0, ims_retry = 0, rat = 0, sip_uri_type = 0;

        reg_state = data[0];
        reg_type = data[1];
        ext_info = data[2];
        dereg_cause = data[3];
        ims_retry = data[4];
        rat = data[5];
        sip_uri_type = data[6];

        DBG("%s: IMS registration info indication (imsRegInfoInd):"
            " reg state: %d, reg type: %d, ext info: %d, dereg cause: %d, ims retry: %d, rat: %d, sip uri type: %d",
            self->slot, reg_state, reg_type, ext_info, dereg_cause, ims_retry, rat, sip_uri_type);
    } else {
        DBG("%s: failed to parse imsRegInfoInd data", self->slot);
    }
}

static
void
mtk_radio_ext_handle_rtt_capability_indication(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    gbinder_reader_copy(&reader, args);
    int call_id = 0, local_cap = 0, remote_cap = 0, local_status = 0, remote_status = 0;

    /* rttCapabilityIndication(RadioIndicationType type, int32_t callId, int32_t localCap,
                               int32_t remoteCap, int32_t localStatus, int32_t remoteStatus) */
    gbinder_reader_copy(&reader, args);
    gbinder_reader_read_int32(&reader, &call_id);
    gbinder_reader_read_int32(&reader, &local_cap);
    gbinder_reader_read_int32(&reader, &remote_cap);
    gbinder_reader_read_int32(&reader, &local_status);
    gbinder_reader_read_int32(&reader, &remote_status);

    DBG("%s: RTT Capability (rttCapabilityIndication): call id: %d, local capability: %d,"
         " remote capability: %d, local status: %d, remote status: %d",
         self->slot, call_id, local_cap, remote_cap, local_status, remote_status);
}

static
void
mtk_radio_ext_handle_send_vops_indication(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    gbinder_reader_copy(&reader, args);
    int vops = 0;

    /* sendVopsIndication(RadioIndicationType type, int32_t vops) */
    gbinder_reader_copy(&reader, args);
    gbinder_reader_read_int32(&reader, &vops);

    DBG("%s: VoPS Indication (sendVopsIndication): VoPS: %d", self->slot, vops);
}

static
void
mtk_radio_ext_handle_sip_call_progress_indicator(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;

    /* sipCallProgressIndicator(RadioIndicationType type, string callId, string dir,
                                string sipMsgType, string method, string responseCode, string reasonText) */
    gbinder_reader_copy(&reader, args);
    const char* call_id = gbinder_reader_read_hidl_string_c(&reader);
    const char* dir = gbinder_reader_read_hidl_string_c(&reader);
    const char* sip_msg_type = gbinder_reader_read_hidl_string_c(&reader);
    const char* method = gbinder_reader_read_hidl_string_c(&reader);
    const char* response_code = gbinder_reader_read_hidl_string_c(&reader);
    const char* reason_text = gbinder_reader_read_hidl_string_c(&reader);

    DBG("%s: SIP Call progress indicator (sipCallProgressIndicator): call id: %s, dir: %s,"
        " SIP message type: %s, method: %s, response code: %s, reason text: %s",
        self->slot, call_id, dir, sip_msg_type, method, response_code, reason_text);
}

static
void
mtk_radio_ext_handle_video_capability_indicator(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;

    /* videoCapabilityIndicator(RadioIndicationType type, string callId,
                                string localVideoCap, string remoteVideoCap) */
    gbinder_reader_copy(&reader, args);
    const char* call_id = gbinder_reader_read_hidl_string_c(&reader);
    const char* local_video_cap = gbinder_reader_read_hidl_string_c(&reader);
    const char* remote_video_cap = gbinder_reader_read_hidl_string_c(&reader);

    DBG("%s: Video capability indicator (videoCapabilityIndicator): call id: %s,"
        " local video capibility: %s, remote video capability: %s",
        self->slot, call_id, local_video_cap, remote_video_cap);
}

static
void
mtk_radio_ext_handle_on_xui(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;

    /* onXui(RadioIndicationType type, string accountId, string broadcastFlag, string xuiInfo) */
    gbinder_reader_copy(&reader, args);
    const char* account_id = gbinder_reader_read_hidl_string_c(&reader);
    const char* broadcast_flag = gbinder_reader_read_hidl_string_c(&reader);
    const char* xui_info = gbinder_reader_read_hidl_string_c(&reader);

    DBG("%s: XUI (onXui): account id: %s, broadcast flag: %s, xui info: %s",
        self->slot, account_id, broadcast_flag, xui_info);
}

static
void
mtk_radio_ext_handle_on_volte_subscription(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    int status = 0;

    /* onVolteSubscription(RadioIndicationType type, int32_t status) */
    gbinder_reader_copy(&reader, args);
    gbinder_reader_read_int32(&reader, &status);

    DBG("%s: VoLTE Subscription (onVolteSubscription): status: %d (%s)", self->slot, status,
        status == 1 ? "VoLTE card" : (status == 2 ? "non VoLTE card" : "Unknown"));
}

static
void
mtk_radio_ext_handle_call_rat_indication(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    GBinderReader reader;
    int domain = 0, rat = 0;

    /* callRatIndication(RadioIndicationType type, int32_t domain, int32_t rat) */
    gbinder_reader_copy(&reader, args);
    gbinder_reader_read_int32(&reader, &domain);
    gbinder_reader_read_int32(&reader, &rat);

    DBG("%s: Call RAT (callRatIndication): domain: %d (%s), rat: %d (%s)", self->slot,
        domain, domain == 0 ? "CS" : (domain == 1 ? "IMS" : "Unknown"),
        rat, rat == 1 ? "LTE" : (rat == 2 ? "Wifi" : "Unknown"));
}

static
void
mtk_radio_ext_handle_sms_status_report(
    MtkRadioExt* self,
    const GBinderReader* args)
{
    /* newSmsStatusReportEx(RadioIndicationType type, vec<uint8_t> pdu) */
    GBinderReader reader;
    const void* pdu;
    gsize count = 0, elem_size = 0;

    gbinder_reader_copy(&reader, args);
    pdu = gbinder_reader_read_hidl_vec(&reader, &count, &elem_size);
    if (pdu && count && elem_size == 1) {
        g_signal_emit(self, mtk_radio_ext_signals[SIGNAL_SMS_STATUS_REPORT],
            0, pdu, (guint)count);
    } else {
        DBG("Failed to parse newSmsStatusReportEx");
    }
}

/* Tells the RIL it can drop the wakelock it holds for what it sent us */
static
void
mtk_radio_ext_ack(
    MtkRadioExt* self)
{
    const gint32 code = MTK_RADIO_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK;
    GBinderLocalRequest* req = gbinder_client_new_request2(self->client, code);

    mtk_radio_ext_call(self, code, 0, req, NULL, NULL, NULL);
    gbinder_local_request_unref(req);
}

static
GBinderLocalReply*
mtk_radio_ext_handle_indication(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data)
{
    MtkRadioExt* self = THIS(user_data);
    const char* iface = gbinder_remote_request_interface(req);
    GBinderReader args;

    gbinder_remote_request_init_reader(req, &args);
    mtk_radio_ext_log_ind(self, code);
    mtk_radio_ext_dump_data(&args);

    if (g_str_equal(iface, MTK_RADIO_IMS_INDICATION)) {
        guint type;
        if (gbinder_reader_read_uint32(&args, &type)) {
            switch(code) {
            case IMS_RADIO_IND_INCOMING_CALL_INDICATION:
                mtk_radio_ext_handle_incoming_call_indication(self, &args);
                return NULL;
            case IMS_RADIO_IND_NEW_SMS_STATUS_REPORT_EX:
                mtk_radio_ext_handle_sms_status_report(self, &args);
                return NULL;
            case IMS_RADIO_IND_CALL_INFO_INDICATION:
                mtk_radio_ext_handle_call_info_indication(self, &args);
                return NULL;
            case IMS_RADIO_IND_SIP_CALL_PROGRESS_INDICATOR:
                mtk_radio_ext_handle_sip_call_progress_indicator(self, &args);
                return NULL;
            case IMS_RADIO_IND_VIDEO_CAPABILITY_INDICATOR:
                mtk_radio_ext_handle_video_capability_indicator(self, &args);
                return NULL;
            case IMS_RADIO_IND_ON_XUI:
                mtk_radio_ext_handle_on_xui(self, &args);
                return NULL;
            case IMS_RADIO_IND_ON_VOLTE_SUBSCRIPTION:
                mtk_radio_ext_handle_on_volte_subscription(self, &args);
                return NULL;
            case IMS_RADIO_IND_IMS_REGISTRATION_INFO:
                mtk_radio_ext_handle_ims_registration_info(self, &args);
                return NULL;
            case IMS_RADIO_IND_IMS_BEARER_INIT:
                mtk_radio_ext_handle_ims_bearer_init(self, &args);
                return NULL;
            case IMS_RADIO_IND_SPEECH_CODEC_INFO_INDICATION:
                mtk_radio_ext_handle_speech_codec_info_indication(self, &args);
                return NULL;
            case IMS_RADIO_IND_IMS_CFG_FEATURE_CHANGED:
                mtk_radio_ext_handle_ims_cfg_feature_changed(self, &args);
                return NULL;
            case IMS_RADIO_IND_IMS_CFG_DYNAMIC_IMS_SWITCH_COMPLETE:
                mtk_radio_ext_handle_ims_cfg_dynamic_ims_switch_complete(self, &args);
                return NULL;
            case IMS_RADIO_IND_IMS_CFG_CONFIG_CHANGED:
                mtk_radio_ext_handle_ims_cfg_config_changed(self, &args);
                return NULL;
            case IMS_RADIO_IND_IMS_CFG_CONFIG_LOADED:
                mtk_radio_ext_handle_ims_cfg_config_loaded(self, &args);
                return NULL;
            case IMS_RADIO_IND_RTT_CAPABILITY_INDICATION:
                mtk_radio_ext_handle_rtt_capability_indication(self, &args);
                return NULL;
            case IMS_RADIO_IND_SEND_VOPS_INDICATION:
                mtk_radio_ext_handle_send_vops_indication(self, &args);
                return NULL;
            case IMS_RADIO_IND_CALL_RAT_INDICATION:
                mtk_radio_ext_handle_call_rat_indication(self, &args);
                return NULL;
            case IMS_RADIO_IND_SIP_REG_INFO_IND:
                mtk_radio_ext_handle_sip_reg_info_ind(self, &args);
                return NULL;
            case IMS_RADIO_IND_IMS_REG_STATUS_REPORT:
                mtk_radio_ext_handle_ims_reg_status_report(self, &args);
                return NULL;
            case IMS_RADIO_IND_IMS_REG_INFO_IND:
                mtk_radio_ext_handle_ims_reg_info_ind(self, &args);
                return NULL;
            }
        } else {
            DBG("Failed to decode IMS indication %s %u", iface, code);
            *status = GBINDER_STATUS_FAILED;
        }
    } else if (g_str_equal(iface, MTK_RADIO_MTK_INDICATION)) {
        guint type;
        if (gbinder_reader_read_uint32(&args, &type)) {
            switch(code) {
            default:
                DBG("Unhandled MTK indication code: %u", code);
                break;
            }
        } else {
            DBG("Failed to decode MTK indication %s %u", iface, code);
            *status = GBINDER_STATUS_FAILED;
        }
    }

    DBG("Unexpected indication %s %u", iface, code);
    *status = GBINDER_STATUS_FAILED;

    return NULL;
}

static
GBinderLocalReply*
mtk_radio_ext_indication(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data)
{
    MtkRadioExt* self = THIS(user_data);
    GBinderLocalReply* reply;
    GBinderReader args;
    guint type = RADIO_IND_UNSOLICITED;

    /* Every indication starts with its RadioIndicationType */
    gbinder_remote_request_init_reader(req, &args);
    gbinder_reader_read_uint32(&args, &type);

    g_object_ref(self);
    reply = mtk_radio_ext_handle_indication(obj, req, code, flags, status,
        user_data);
    if (type == RADIO_IND_ACK_EXP) {
        mtk_radio_ext_ack(self);
    }
    g_object_unref(self);
    return reply;
}

/*
 * Hands a response to the request waiting for it. A HIDL response comes
 * with args, an AIDL one with aidl_args; either may be NULL.
 */
static
void
mtk_radio_ext_complete(
    MtkRadioExt* self,
    const char* iface,
    guint code,
    const RadioResponseInfo* info,
    const GBinderReader* args,
    MtkAidlParcel* aidl_args,
    int* status)
{
    if (info && info->serial) {
        MtkRadioExtRequest* pending = g_hash_table_lookup(self->requests,
            KEY(info->serial));

        if (pending && pending->response_code == (gint32)code) {
            g_object_ref(self);
            if (aidl_args && pending->handle_aidl_response) {
                pending->handle_aidl_response(pending, info, aidl_args);
            } else if (pending->handle_response) {
                pending->handle_response(pending, info, args);
            }
            g_hash_table_remove(self->requests, KEY(info->serial));
            g_object_unref(self);
        } else {
            if (pending) {
                /* responses like setImsCfgFeatureValue or setImsCfg don't actually have anything to return (they just return RadioError if available)
                   this will cause a lot of false positives because we assume a request is always available (else its unexpected)
                   but this is not the cause, at least not when response doesn't return anything but a possible error message (which goes for a lot of IMS methods!)
                   so lets only mark the status as failed if a request payload does exist and we really don't have a response for it */
                DBG("Unexpected response %s %u, expected response code is %d", iface, code, pending->response_code);
                *status = GBINDER_STATUS_FAILED;
            }
        }
    } else {
        DBG("Failed to parse RadioResponseInfo %s %u", iface, code);
        *status = GBINDER_STATUS_FAILED;
    }
}

static
GBinderLocalReply*
mtk_radio_ext_response(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data)
{
    MtkRadioExt* self = THIS(user_data);
    const char* iface = gbinder_remote_request_interface(req);
    GBinderReader reader;
    const RadioResponseInfo* info;

    gbinder_remote_request_init_reader(req, &reader);

    info = gbinder_reader_read_hidl_struct(&reader, RadioResponseInfo);
    mtk_radio_ext_log_resp(self, code, info ? info->serial : 0);
    mtk_radio_ext_dump_data(&reader);

    if (info && info->type == RADIO_RESP_SOLICITED_ACK_EXP) {
        mtk_radio_ext_ack(self);
    }

    mtk_radio_ext_complete(self, iface, code, info, &reader, NULL, status);
    return NULL;
}

/*==========================================================================*
 * Wi-Fi calling (MWI), over HIDL and AIDL
 *==========================================================================*/

typedef struct mtk_radio_ext_mwi_ind {
    const char* name;
    guint code;
    gboolean strings;   /* or else ints */
} MtkRadioExtMwiInd;

#define MWI_IND_(code, name, NAME, strings) { #name, code, strings },
static const MtkRadioExtMwiInd mtk_radio_ext_mwi_hidl[] = {
    MTK_RADIO_MWI_INDICATION_3_0(MWI_IND_)
};
static const MtkRadioExtMwiInd mtk_radio_ext_mwi_aidl[] = {
    MTK_AIDL_MWI_INDICATION_1(MWI_IND_)
};
#undef MWI_IND_

static
const MtkRadioExtMwiInd*
mtk_radio_ext_mwi_ind(
    MtkRadioExt* self,
    guint code)
{
    const MtkRadioExtMwiInd* table = self->aidl ? mtk_radio_ext_mwi_aidl :
        mtk_radio_ext_mwi_hidl;
    const guint count = self->aidl ? G_N_ELEMENTS(mtk_radio_ext_mwi_aidl) :
        G_N_ELEMENTS(mtk_radio_ext_mwi_hidl);
    guint i;

    for (i = 0; i < count; i++) {
        if (table[i].code == code) {
            return table + i;
        }
    }
    return NULL;
}

static
const char*
mtk_radio_ext_mwi_ind_name(
    MtkRadioExt* self,
    guint code)
{
    const MtkRadioExtMwiInd* ind = mtk_radio_ext_mwi_ind(self, code);

    return ind ? ind->name : NULL;
}

static
gboolean
mtk_radio_ext_mwi_ind_has_strings(
    MtkRadioExt* self,
    guint code)
{
    const MtkRadioExtMwiInd* ind = mtk_radio_ext_mwi_ind(self, code);

    return ind && ind->strings;
}

static
void
mtk_radio_ext_mwi_strings(
    MtkRadioExt* self,
    guint code,
    char** strv)
{
    const guint location = self->aidl ? MTK_AIDL_MWI_IND_ON_LOCATION_REQUEST :
        MTK_RADIO_MWI_IND_ON_LOCATION_REQUEST;
    const guint n = strv ? g_strv_length(strv) : 0;
    char* text = strv ? g_strjoinv(", ", strv) : NULL;

    DBG("%s: %s [%s]", self->slot, mtk_radio_ext_mwi_ind_name(self, code),
        text ? text : "");
    g_free(text);

    /* The account id and broadcast flag come first, the answer repeats them */
    if (code == location) {
        g_signal_emit(self, mtk_radio_ext_signals[SIGNAL_LOCATION_REQUEST], 0,
            n > 0 ? strv[0] : "0", n > 1 ? strv[1] : "0");
    }
}

static
void
mtk_radio_ext_mwi_ints(
    MtkRadioExt* self,
    guint code,
    const gint32* values,
    guint count)
{
    const guint thresholds = self->aidl ?
        MTK_AIDL_MWI_IND_ON_WIFI_MONITORING_THRESHOULD_CHANGED :
        MTK_RADIO_MWI_IND_ON_WIFI_MONITORING_THRESHOULD_CHANGED;
    GString* buf = g_string_new(NULL);
    guint i;

    for (i = 0; i < count; i++) {
        g_string_append_printf(buf, i ? ", %d" : "%d", values[i]);
    }
    DBG("%s: %s [%s]", self->slot, mtk_radio_ext_mwi_ind_name(self, code),
        buf->str);
    g_string_free(buf, TRUE);

    /*
     * Whether to report, how many levels, then the levels. The Q25 sends
     * one more value after them ("1 3 -90 -75 -85 0"), of unknown meaning.
     */
    if (code == thresholds) {
        if (count >= 2 && values[1] >= 0 && (guint)values[1] <= count - 2) {
            g_signal_emit(self, mtk_radio_ext_signals[SIGNAL_RSSI_THRESHOLDS],
                0, values[0] != 0, values + 2, (guint)values[1]);
        } else {
            DBG("%s: thresholds make no sense", self->slot);
        }
    }
}

static
GBinderLocalReply*
mtk_radio_ext_mwi_indication(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data)
{
    MtkRadioExt* self = THIS(user_data);
    GBinderReader reader;
    guint32 type = RADIO_IND_UNSOLICITED;

    gbinder_remote_request_init_reader(req, &reader);
    mtk_radio_ext_dump_data(&reader);
    if (!mtk_radio_ext_mwi_ind_name(self, code) ||
        !gbinder_reader_read_uint32(&reader, &type)) {
        DBG("%s: unexpected MWI indication %u", self->slot, code);
        *status = GBINDER_STATUS_FAILED;
        return NULL;
    }

    g_object_ref(self);
    if (mtk_radio_ext_mwi_ind_has_strings(self, code)) {
        char** strv = gbinder_reader_read_hidl_string_vec(&reader);

        mtk_radio_ext_mwi_strings(self, code, strv);
        g_strfreev(strv);
    } else {
        gsize count = 0;
        const gint32* values = gbinder_reader_read_hidl_vec1(&reader, &count,
            sizeof(gint32));

        mtk_radio_ext_mwi_ints(self, code, values, values ? count : 0);
    }
    if (type == RADIO_IND_ACK_EXP) {
        mtk_radio_ext_ack(self);
    }
    g_object_unref(self);
    return NULL;
}

/*==========================================================================*
 * AIDL callbacks
 *==========================================================================*/

/* What the transaction holds from where the reader is, in AIDL terms */
static
void
mtk_radio_ext_aidl_parcel(
    MtkAidlParcel* parcel,
    const GBinderReader* reader)
{
    gsize size = 0;
    const guint8* data = gbinder_reader_get_data(reader, &size);
    /*
     * The data is the whole transaction, interface token and all, and the
     * reader ends where it does: what's left of it is what's ours.
     */
    const gsize left = MIN(gbinder_reader_bytes_remaining(reader), size);

    mtk_aidl_parcel_init(parcel, data ? data + (size - left) : NULL, left);
}

/* Acknowledges, on the interface it came from, what asked for it */
static
void
mtk_radio_ext_aidl_ack(
    MtkRadioExt* self,
    const char* iface)
{
    GBinderClient* client = NULL;
    gint32 code = 0;

    if (!g_strcmp0(iface, MTK_AIDL_IMS_RESPONSE) ||
        !g_strcmp0(iface, MTK_AIDL_IMS_INDICATION) ||
        !g_strcmp0(iface, MTK_AIDL_MWI_RESPONSE) ||
        !g_strcmp0(iface, MTK_AIDL_MWI_INDICATION)) {
        /* MWI is a part of IMtkRadioExIms, and acknowledged there */
        client = self->client;
        code = MTK_AIDL_IMS_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK;
    } else if (!g_strcmp0(iface, MTK_AIDL_VOICE_RESPONSE) ||
        !g_strcmp0(iface, MTK_AIDL_VOICE_INDICATION)) {
        client = self->voice_client;
        code = MTK_AIDL_VOICE_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK;
    } else if (!g_strcmp0(iface, MTK_AIDL_ATCI_RESPONSE) ||
        !g_strcmp0(iface, MTK_AIDL_ATCI_INDICATION)) {
        client = self->modem_client;
        code = MTK_AIDL_MODEM_REQ_RESPONSE_ACKNOWLEDGEMENT_MTK;
    }

    if (client) {
        GBinderLocalRequest* req = gbinder_client_new_request2(client, code);

        mtk_radio_ext_call2(self, client, code, 0, req, NULL, NULL, NULL);
        gbinder_local_request_unref(req);
    }
}

static
GBinderLocalReply*
mtk_radio_ext_aidl_response(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data)
{
    MtkRadioExt* self = THIS(user_data);
    const char* iface = gbinder_remote_request_interface(req);
    GBinderReader reader;
    MtkAidlParcel parcel;
    MtkAidlResponseInfo aidl_info;
    RadioResponseInfo info;
    gboolean ok;

    gbinder_remote_request_init_reader(req, &reader);
    mtk_radio_ext_dump_data(&reader);
    mtk_radio_ext_aidl_parcel(&parcel, &reader);
    ok = mtk_aidl_read_response_info(&parcel, &aidl_info);
    DBG("%s> %s %u [%08x] error %d", self->slot, iface, code,
        aidl_info.serial, aidl_info.error);

    if (ok && aidl_info.type == RADIO_RESP_SOLICITED_ACK_EXP) {
        mtk_radio_ext_aidl_ack(self, iface);
    }

    memset(&info, 0, sizeof(info));
    info.type = aidl_info.type;
    info.serial = aidl_info.serial;
    info.error = aidl_info.error;

    mtk_radio_ext_complete(self, iface, code, ok ? &info : NULL, NULL,
        &parcel, status);
    return NULL;
}

static
void
mtk_radio_ext_aidl_incoming_call(
    MtkRadioExt* self,
    MtkAidlParcel* args)
{
    MtkAidlIncomingCall call;

    /* incomingCallIndication(int type, IncomingCallNotification notify) */
    if (mtk_aidl_read_incoming_call(args, &call)) {
        const guint code = MTK_AIDL_VOICE_REQ_SET_CALL_INDICATION;
        GBinderClient* client = self->voice_client;
        GBinderLocalRequest* req = gbinder_client_new_request2(client, code);
        const guint serial = mtk_radio_ext_new_req_id();
        GBinderWriter writer;

        DBG("%s: IncomingCallNotification callId:%s number:%s type:%s"
            " callMode:%s seqNo:%s", self->slot,
            call.call_id ? call.call_id : "",
            call.number ? call.number : "",
            call.type ? call.type : "",
            call.call_mode ? call.call_mode : "",
            call.seq_no ? call.seq_no : "");

        /* setCallIndication(serial, mode, callId, seqNumber, cause, id) */
        gbinder_local_request_init_writer(req, &writer);
        gbinder_writer_append_int32(&writer, serial);
        gbinder_writer_append_int32(&writer,
            IMS_ALLOW_INCOMING_CALL_INDICATION);
        gbinder_writer_append_int32(&writer,
            call.call_id ? atoi(call.call_id) : 0);
        gbinder_writer_append_int32(&writer,
            call.seq_no ? atoi(call.seq_no) : 0);
        gbinder_writer_append_int32(&writer, -1); /* cause */
        mtk_radio_ext_aidl_end(&writer);

        mtk_radio_ext_call2(self, client, code, serial, req, NULL, NULL,
            NULL);
        gbinder_local_request_unref(req);
        mtk_aidl_incoming_call_clear(&call);
    } else {
        ofono_warn("%s: malformed IncomingCallNotification", self->slot);
    }
}

static
void
mtk_radio_ext_aidl_call_info(
    MtkRadioExt* self,
    MtkAidlParcel* args)
{
    char** data = NULL;
    MtkUtilCallInfo info;

    /* callInfoIndication(int type, String[] info) */
    if (mtk_aidl_read_string_array(args, &data) &&
        mtk_util_parse_call_info(data, &info)) {
        DBG("%s: callInfoIndication callId:%u msgType:%u callMode:%u"
            " number:%s", self->slot, info.call_id, info.msg_type,
            info.call_mode, info.number);
        g_signal_emit(self, mtk_radio_ext_signals[SIGNAL_CALL_INFO], 0,
            info.call_id, info.msg_type, info.call_mode, info.number);
    } else {
        DBG("%s: failed to parse callInfoIndication data", self->slot);
    }
    g_strfreev(data);
}

static
void
mtk_radio_ext_aidl_ims_reg_status(
    MtkRadioExt* self,
    MtkAidlParcel* args)
{
    MtkAidlImsRegStatus status;

    /* imsRegStatusReport(int type, ImsRegStatusInfo report) */
    if (mtk_aidl_read_ims_reg_status(args, &status)) {
        DBG("%s: ImsRegStatusInfo report_type:%d account_id:%d"
            " expire_time:%d error_code:%d uri:%s error_msg:%s",
            self->slot, status.report_type, status.account_id,
            status.expire_time, status.error_code,
            status.uri ? status.uri : "",
            status.error_msg ? status.error_msg : "");
        g_signal_emit(self,
            mtk_radio_ext_signals[SIGNAL_IMS_REG_STATUS_CHANGED], 0,
            (guint)status.report_type);
        mtk_aidl_ims_reg_status_clear(&status);
    } else {
        DBG("%s: failed to parse ImsRegStatusInfo", self->slot);
    }
}

static
void
mtk_radio_ext_aidl_ims_registration_info(
    MtkRadioExt* self,
    MtkAidlParcel* args)
{
    gint32 state, capability;

    /* imsRegistrationInfo(int type, int registerState, int capability) */
    if (mtk_aidl_read_int32(args, &state) &&
        mtk_aidl_read_int32(args, &capability)) {
        DBG("%s: imsRegistrationInfo register state: %d, capability: %d",
            self->slot, state, capability);
        g_signal_emit(self,
            mtk_radio_ext_signals[SIGNAL_IMS_REGISTRATION_INFO_CHANGED], 0,
            state, capability);
    } else {
        DBG("%s: failed to parse imsRegistrationInfo", self->slot);
    }
}

static
void
mtk_radio_ext_aidl_sms_status_report(
    MtkRadioExt* self,
    MtkAidlParcel* args)
{
    const guint8* pdu;
    guint len;

    /* newSmsStatusReportEx(int type, byte[] pdu) */
    if (mtk_aidl_read_byte_array(args, &pdu, &len) && len) {
        g_signal_emit(self, mtk_radio_ext_signals[SIGNAL_SMS_STATUS_REPORT],
            0, pdu, len);
    } else {
        DBG("%s: failed to parse newSmsStatusReportEx", self->slot);
    }
}

static
void
mtk_radio_ext_aidl_new_sms(
    MtkRadioExt* self,
    MtkAidlParcel* args)
{
    const guint8* pdu;
    guint len;

    /* newSmsEx(int type, byte[] pdu), the SMSC address and the TPDU */
    if (mtk_aidl_read_byte_array(args, &pdu, &len) && len) {
        DBG("%s: newSmsEx, %u bytes", self->slot, len);
        g_signal_emit(self, mtk_radio_ext_signals[SIGNAL_NEW_SMS], 0,
            pdu, len);
    } else {
        /* Nobody can take it, so don't leave the modem waiting for us */
        ofono_warn("%s: failed to parse newSmsEx", self->slot);
        mtk_radio_ext_ack_incoming_sms(self, FALSE);
    }
}

/*
 * An indication that only goes to the log. The layout says what it holds
 * after its RadioIndicationType: i an int, s a String, S a String[] and
 * I an int[].
 */
static
void
mtk_radio_ext_aidl_log(
    MtkRadioExt* self,
    const char* name,
    const char* layout,
    MtkAidlParcel* args)
{
    GString* buf = g_string_new(NULL);
    gboolean ok = TRUE;
    const char* p;

    for (p = layout; *p && ok; p++) {
        gint32 value;
        gint32* values = NULL;
        char* str = NULL;
        char** strv = NULL;
        guint count = 0, i;

        switch (*p) {
        case 'i':
            if ((ok = mtk_aidl_read_int32(args, &value))) {
                g_string_append_printf(buf, " %d", value);
            }
            break;
        case 's':
            if ((ok = mtk_aidl_read_string(args, &str))) {
                g_string_append_printf(buf, " \"%s\"", str ? str : "");
                g_free(str);
            }
            break;
        case 'S':
            if ((ok = mtk_aidl_read_string_array(args, &strv))) {
                g_string_append(buf, " [");
                for (i = 0; strv && strv[i]; i++) {
                    g_string_append_printf(buf, i ? ", %s" : "%s", strv[i]);
                }
                g_string_append_c(buf, ']');
                g_strfreev(strv);
            }
            break;
        case 'I':
            if ((ok = mtk_aidl_read_int32_array(args, &values, &count))) {
                g_string_append(buf, " [");
                for (i = 0; i < count; i++) {
                    g_string_append_printf(buf, i ? ", %d" : "%d", values[i]);
                }
                g_string_append_c(buf, ']');
                g_free(values);
            }
            break;
        default:
            ok = FALSE;
            break;
        }
    }
    DBG("%s: %s%s%s", self->slot, name, buf->str, ok ? "" : " (cut short)");
    g_string_free(buf, TRUE);
}

/* Indications that only go to the log, all of them a few ints */
static
void
mtk_radio_ext_aidl_log_ints(
    MtkRadioExt* self,
    const char* name,
    MtkAidlParcel* args)
{
    GString* buf = g_string_new(NULL);
    gint32 value;
    guint i;

    for (i = 0; i < 6 && mtk_aidl_read_int32(args, &value); i++) {
        g_string_append_printf(buf, " %d", value);
    }
    DBG("%s: %s%s", self->slot, name, buf->str);
    g_string_free(buf, TRUE);
}

static
void
mtk_radio_ext_aidl_ims_reg_info_ind(
    MtkRadioExt* self,
    MtkAidlParcel* args)
{
    gint32* info = NULL;
    guint count = 0;

    /* imsRegInfoInd(int type, int[] info) */
    if (mtk_aidl_read_int32_array(args, &info, &count) && count >= 7) {
        DBG("%s: imsRegInfoInd reg state: %d, reg type: %d, ext info: %d,"
            " dereg cause: %d, ims retry: %d, rat: %d, sip uri type: %d",
            self->slot, info[0], info[1], info[2], info[3], info[4],
            info[5], info[6]);
    } else {
        DBG("%s: failed to parse imsRegInfoInd", self->slot);
    }
    g_free(info);
}

static
void
mtk_radio_ext_aidl_mwi_indication(
    MtkRadioExt* self,
    guint code,
    MtkAidlParcel* args)
{
    if (!mtk_radio_ext_mwi_ind_name(self, code)) {
        DBG("%s: unhandled MWI indication %u", self->slot, code);
    } else if (mtk_radio_ext_mwi_ind_has_strings(self, code)) {
        char** strv = NULL;

        if (mtk_aidl_read_string_array(args, &strv)) {
            mtk_radio_ext_mwi_strings(self, code, strv);
        } else {
            DBG("%s: failed to decode MWI indication %u", self->slot, code);
        }
        g_strfreev(strv);
    } else {
        gint32* values = NULL;
        guint count = 0;

        if (mtk_aidl_read_int32_array(args, &values, &count)) {
            mtk_radio_ext_mwi_ints(self, code, values, count);
        } else {
            DBG("%s: failed to decode MWI indication %u", self->slot, code);
        }
        g_free(values);
    }
}

static
GBinderLocalReply*
mtk_radio_ext_aidl_indication(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data)
{
    MtkRadioExt* self = THIS(user_data);
    const char* iface = gbinder_remote_request_interface(req);
    GBinderReader reader;
    MtkAidlParcel args;
    gint32 type;

    gbinder_remote_request_init_reader(req, &reader);
    mtk_radio_ext_dump_data(&reader);
    mtk_radio_ext_aidl_parcel(&args, &reader);

    /* Every indication starts with its RadioIndicationType */
    if (!mtk_aidl_read_int32(&args, &type)) {
        DBG("%s: failed to decode indication %s %u", self->slot, iface, code);
        *status = GBINDER_STATUS_FAILED;
        return NULL;
    }

    g_object_ref(self);
    if (!g_strcmp0(iface, MTK_AIDL_IMS_INDICATION)) {
        switch (code) {
        case MTK_AIDL_IMS_IND_CALL_INFO_INDICATION:
            mtk_radio_ext_aidl_call_info(self, &args);
            break;
        case MTK_AIDL_IMS_IND_IMS_REG_STATUS_REPORT:
            mtk_radio_ext_aidl_ims_reg_status(self, &args);
            break;
        case MTK_AIDL_IMS_IND_IMS_REGISTRATION_INFO:
            mtk_radio_ext_aidl_ims_registration_info(self, &args);
            break;
        case MTK_AIDL_IMS_IND_NEW_SMS_STATUS_REPORT_EX:
            mtk_radio_ext_aidl_sms_status_report(self, &args);
            break;
        case MTK_AIDL_IMS_IND_IMS_REG_INFO_IND:
            mtk_radio_ext_aidl_ims_reg_info_ind(self, &args);
            break;
        case MTK_AIDL_IMS_IND_IMS_BEARER_INIT:
            mtk_radio_ext_aidl_log_ints(self, "imsBearerInit", &args);
            break;
        case MTK_AIDL_IMS_IND_SEND_VOPS_INDICATION:
            mtk_radio_ext_aidl_log_ints(self, "sendVopsIndication vops",
                &args);
            break;
        case MTK_AIDL_IMS_IND_ON_VOLTE_SUBSCRIPTION:
            /* 1 is a VoLTE card, 2 one without */
            mtk_radio_ext_aidl_log_ints(self, "onVolteSubscription", &args);
            break;
        case MTK_AIDL_IMS_IND_CALL_RAT_INDICATION:
            mtk_radio_ext_aidl_log_ints(self, "callRatIndication domain, rat",
                &args);
            break;
        case MTK_AIDL_IMS_IND_IMS_CFG_FEATURE_CHANGED:
            mtk_radio_ext_aidl_log_ints(self,
                "imsCfgFeatureChanged phone, feature, value", &args);
            break;
        case MTK_AIDL_IMS_IND_IMS_CFG_CONFIG_LOADED:
            mtk_radio_ext_aidl_log_ints(self, "imsCfgConfigLoaded", &args);
            break;
        case MTK_AIDL_IMS_IND_NEW_SMS_EX:
            mtk_radio_ext_aidl_new_sms(self, &args);
            break;
        case MTK_AIDL_IMS_IND_IMS_BEARER_STATE_NOTIFY:
            /*
             * The modem sets up the IMS PDN itself (md_auto_setup_ims), so
             * there's nothing to confirm
             */
            mtk_radio_ext_aidl_log(self,
                "imsBearerStateNotify aid, action, capability", "iis", &args);
            break;
        case MTK_AIDL_IMS_IND_SIP_REG_INFO_IND:
            mtk_radio_ext_aidl_log(self,
                "sipRegInfoInd account, response code, info", "iiS", &args);
            break;
        case MTK_AIDL_IMS_IND_EREGRT_INFO_IND:
            mtk_radio_ext_aidl_log(self, "eregrtInfoInd", "I", &args);
            break;
        case MTK_AIDL_IMS_IND_ON_XUI:
            mtk_radio_ext_aidl_log(self, "onXui account, broadcast flag, xui",
                "sss", &args);
            break;
        default:
            DBG("%s: unhandled IMS indication %u", self->slot, code);
            break;
        }
    } else if (!g_strcmp0(iface, MTK_AIDL_VOICE_INDICATION)) {
        if (code == MTK_AIDL_VOICE_IND_INCOMING_CALL_INDICATION) {
            mtk_radio_ext_aidl_incoming_call(self, &args);
        } else {
            DBG("%s: unhandled voice indication %u", self->slot, code);
        }
    } else if (!g_strcmp0(iface, MTK_AIDL_MWI_INDICATION)) {
        mtk_radio_ext_aidl_mwi_indication(self, code, &args);
    } else if (g_strcmp0(iface, MTK_AIDL_ATCI_INDICATION)) {
        /* ATCI indications aren't of interest, anything else is a surprise */
        DBG("%s: unexpected indication %s %u", self->slot, iface, code);
        *status = GBINDER_STATUS_FAILED;
    }

    if (type == RADIO_IND_ACK_EXP) {
        mtk_radio_ext_aidl_ack(self, iface);
    }
    g_object_unref(self);
    return NULL;
}

static
GBinderLocalReply*
mtk_radio_ext_aidl_atci_response(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data)
{
    MtkRadioExt* self = THIS(user_data);
    GBinderReader reader;
    MtkAidlParcel args;
    MtkAidlResponseInfo info;
    const guint8* bytes = NULL;
    guint len = 0;

    /* sendAtciResponse(RadioResponseInfo info, byte[] data) */
    gbinder_remote_request_init_reader(req, &reader);
    mtk_radio_ext_aidl_parcel(&args, &reader);
    if (code != MTK_AIDL_ATCI_RESP_SEND_ATCI_RESPONSE ||
        !mtk_aidl_read_response_info(&args, &info) ||
        !mtk_aidl_read_byte_array(&args, &bytes, &len)) {
        DBG("%s: failed to parse sendAtciResponse", self->slot);
        *status = GBINDER_STATUS_FAILED;
        return NULL;
    }

    if (info.type == RADIO_RESP_SOLICITED_ACK_EXP) {
        mtk_radio_ext_aidl_ack(self, MTK_AIDL_ATCI_RESPONSE);
    }
    if (!dbus_ext_handle_atci_response(self->dbus, info.serial,
        info.error == RADIO_ERROR_NONE, bytes, len)) {
        DBG("Failed to handle ATCI response through D-Bus extension");
        *status = GBINDER_STATUS_FAILED;
    }
    return NULL;
}

static
GBinderLocalReply*
mtk_radio_ext_atci_response(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data)
{
    GBinderReader reader;
    const AtciResponseInfo* info;
    const void *vec_data;
    gsize count = 0, elem_size = 0;
    MtkRadioExt* self = THIS(user_data);

    gbinder_remote_request_init_reader(req, &reader);
    info = gbinder_reader_read_hidl_struct(&reader, AtciResponseInfo);
    if (!info) {
        DBG("Failed to parse AtciResponseInfo");
        *status = GBINDER_STATUS_FAILED;
        return NULL;
    }

    vec_data = gbinder_reader_read_hidl_vec(&reader, &count, &elem_size);
    if (count && elem_size != 1) {
        vec_data = NULL;
    }

    /* Hand off response processing to the D-Bus extension */
    if (!dbus_ext_handle_atci_response(self->dbus, info->serial,
        info->error == RADIO_ERROR_NONE, vec_data, count)) {
        DBG("Failed to handle ATCI response through D-Bus extension");
        *status = GBINDER_STATUS_FAILED;
    } else {
        DBG("ATCI response successfully passed to D-Bus extension");
        *status = GBINDER_STATUS_OK;
    }

    return NULL;
}

static
GBinderLocalReply*
mtk_radio_ext_atci_indication(
    GBinderLocalObject* obj,
    GBinderRemoteRequest* req,
    guint code,
    guint flags,
    int* status,
    void* user_data)
{
    /* We do not care about ATCI indications (nor do we know even when they are sent) */
    return NULL;
}

static
void
mtk_radio_ext_sms_result_response(
    MtkRadioExtRequest* req,
    const RadioResponseInfo* info,
    const GBinderReader* args)
{
    MtkRadioExt* self = req->radio;
    MtkRadioExtSmsResultRequest* sms_req = (MtkRadioExtSmsResultRequest*)req;
    guint msg_ref = 0;

    if (args) {
        GBinderReader reader;
        const RadioSendSmsResult* res;

        gbinder_reader_copy(&reader, args);
        res = gbinder_reader_read_hidl_struct(&reader, RadioSendSmsResult);
        if (res) {
            /*
             * The modem assigns the message reference, the network
             * quotes it in the status report, and nothing else knows it.
             */
            msg_ref = res->messageRef;
            DBG("ims sms msg ref: %u, err: %d", msg_ref, res->errorCode);
        } else {
            ofono_warn("Could not read the message reference of the sent SMS");
        }
    }

    if (sms_req->complete) {
        sms_req->complete(self, info->error, msg_ref, req->user_data);
    }
}

static
void
mtk_radio_ext_sms_result_aidl_response(
    MtkRadioExtRequest* req,
    const RadioResponseInfo* info,
    MtkAidlParcel* args)
{
    MtkRadioExt* self = req->radio;
    MtkRadioExtSmsResultRequest* sms_req = (MtkRadioExtSmsResultRequest*)req;
    MtkAidlSendSmsResult res;
    guint msg_ref = 0;

    /* sendImsSmsExResponse(RadioResponseInfo info, SendSmsResult sms) */
    if (mtk_aidl_read_send_sms_result(args, &res)) {
        msg_ref = res.message_ref;
        DBG("ims sms msg ref: %u, err: %d", msg_ref, res.error_code);
    } else if (!info->error) {
        ofono_warn("Could not read the message reference of the sent SMS");
    }

    if (sms_req->complete) {
        sms_req->complete(self, info->error, msg_ref, req->user_data);
    }
}

static
void
mtk_radio_ext_result_response(
    MtkRadioExtRequest* req,
    const RadioResponseInfo* info,
    const GBinderReader* args)
{
    MtkRadioExt* self = req->radio;
    MtkRadioExtResultRequest* result_req = (MtkRadioExtResultRequest*)req;

    if (result_req->complete) {
        // responses without RadioResponseInfo get discarded earlier
        result_req->complete(self, info->error, req->user_data);
    }
}

static
void
mtk_radio_ext_sms_result_fail(
    MtkRadioExtRequest* req)
{
    MtkRadioExtSmsResultRequest* sms_req = (MtkRadioExtSmsResultRequest*)req;

    if (sms_req->complete) {
        /*
         * Without an answer nobody knows whether it went out, and a
         * failure would make ofono send it again.
         */
        sms_req->complete(req->radio, req->timed_out ?
            MTK_RADIO_EXT_RESULT_NO_ANSWER : RADIO_ERROR_GENERIC_FAILURE, 0,
            req->user_data);
    }
}

static
void
mtk_radio_ext_result_fail(
    MtkRadioExtRequest* req)
{
    MtkRadioExtResultRequest* result_req = (MtkRadioExtResultRequest*)req;

    if (result_req->complete) {
        result_req->complete(req->radio, RADIO_ERROR_GENERIC_FAILURE,
            req->user_data);
    }
}

/* Completes the request with an error, this frees it */
static
void
mtk_radio_ext_request_abort(
    MtkRadioExtRequest* req)
{
    MtkRadioExt* self = g_object_ref(req->radio);
    const guint id = req->id;

    req->fail(req);
    g_hash_table_remove(self->requests, KEY(id));
    g_object_unref(self);
}

static
gboolean
mtk_radio_ext_request_timeout(
    gpointer user_data)
{
    MtkRadioExtRequest* req = user_data;

    ofono_warn("%s: no response to request %u", req->radio->slot, req->id);
    req->timeout_id = 0;
    req->timed_out = TRUE;
    mtk_radio_ext_request_abort(req);
    return G_SOURCE_REMOVE;
}

static
void
mtk_radio_ext_request_default_free(
    MtkRadioExtRequest* req)
{
    if (req->destroy) {
        req->destroy(req->user_data);
    }
    g_free(req);
}

static
void
mtk_radio_ext_request_destroy(
    gpointer user_data)
{
    MtkRadioExtRequest* req = user_data;

    if (req->timeout_id) {
        g_source_remove(req->timeout_id);
    }
    gbinder_client_cancel(req->client, req->tx);
    req->free(req);
}

static
gpointer
mtk_radio_ext_request_alloc(
    MtkRadioExt* self,
    gint32 resp,
    MtkRadioExtRequestHandlerFunc handler,
    void (*fail)(MtkRadioExtRequest* req),
    GDestroyNotify destroy,
    void* user_data,
    gsize size)
{
    MtkRadioExtRequest* req = g_malloc0(size);

    req->radio = self;
    req->client = self->client;
    req->response_code = resp;
    req->handle_response = handler;
    req->fail = fail;
    req->id = mtk_radio_ext_new_req_id();
    req->free = mtk_radio_ext_request_default_free;
    req->destroy = destroy;
    req->user_data = user_data;
    req->timeout_id = g_timeout_add_seconds(MTK_RADIO_REQUEST_TIMEOUT_SEC,
        mtk_radio_ext_request_timeout, req);
    g_hash_table_insert(self->requests, KEY(req->id), req);
    return req;
}

static
MtkRadioExtSmsResultRequest*
mtk_radio_ext_sms_result_request_new(
    MtkRadioExt* self,
    gint32 resp,
    MtkRadioExtSmsResultFunc complete,
    GDestroyNotify destroy,
    void* user_data)
{
    MtkRadioExtSmsResultRequest* req =
        (MtkRadioExtSmsResultRequest*)mtk_radio_ext_request_alloc(self, resp,
            mtk_radio_ext_sms_result_response, mtk_radio_ext_sms_result_fail,
            destroy, user_data,
            sizeof(MtkRadioExtSmsResultRequest));

    req->base.handle_aidl_response = mtk_radio_ext_sms_result_aidl_response;
    req->complete = complete;
    return req;
}

static
MtkRadioExtResultRequest*
mtk_radio_ext_result_request_new(
    MtkRadioExt* self,
    gint32 resp,
    MtkRadioExtResultFunc complete,
    GDestroyNotify destroy,
    void* user_data)
{
    MtkRadioExtResultRequest* req =
        (MtkRadioExtResultRequest*)mtk_radio_ext_request_alloc(self, resp,
            mtk_radio_ext_result_response, mtk_radio_ext_result_fail,
            destroy, user_data,
            sizeof(MtkRadioExtResultRequest));

    req->complete = complete;
    return req;
}

static
void
mtk_radio_ext_request_sent(
    GBinderClient* client,
    GBinderRemoteReply* reply,
    int status,
    void* user_data)
{
    MtkRadioExtRequest* req = user_data;

    req->tx = 0;
    if (status != GBINDER_STATUS_OK) {
        DBG("%s: request %u failed to send: %d", req->radio->slot, req->id,
            status);
        mtk_radio_ext_request_abort(req);
    }
}

static
gulong
mtk_radio_ext_submit_request(
    MtkRadioExtRequest* request,
    gint32 code,
    gint32 serial,
    GBinderLocalRequest* args)
{
    return (request->tx = mtk_radio_ext_call2(request->radio,
        request->client, code, serial, args, mtk_radio_ext_request_sent,
        NULL, request));
}

/* Over AIDL some requests go to IMtkRadioExVoice, the rest to the IMS one */
static
GBinderClient*
mtk_radio_ext_client(
    MtkRadioExt* self,
    gboolean voice)
{
    return (voice && self->aidl) ? self->voice_client : self->client;
}

static
guint
mtk_radio_ext_result_request_submit(
    MtkRadioExt* self,
    gboolean voice,
    gint32 req_code,
    gint32 resp_code,
    MtkRadioExtArgWriteFunc write_args,
    MtkRadioExtResultFunc complete,
    GDestroyNotify destroy,
    void* user_data,
    ...)
{
    if (G_LIKELY(self)) {
        GBinderLocalRequest* args;
        GBinderWriter writer;
        MtkRadioExtResultRequest* req =
            mtk_radio_ext_result_request_new(self, resp_code,
                complete, destroy, user_data);
        const guint req_id = req->base.id;

        req->base.client = mtk_radio_ext_client(self, voice);
        args = gbinder_client_new_request2(req->base.client, req_code);
        gbinder_local_request_init_writer(args, &writer);
        gbinder_writer_append_int32(&writer, req_id);
        if (write_args) {
            va_list va;

            va_start(va, user_data);
            write_args(&writer, va);
            va_end(va);
        }
        if (self->aidl) {
            mtk_radio_ext_aidl_end(&writer);
        }

        /* Submit the request */
        mtk_radio_ext_submit_request(&req->base, req_code, req_id, args);
        gbinder_local_request_unref(args);
        if (req->base.tx) {
            /* Success */
            return req_id;
        }

        /* The caller cleans up after a failure, don't do it twice */
        req->base.destroy = NULL;
        g_hash_table_remove(self->requests, KEY(req_id));
    }
    return 0;
}

/* For requests whose response goes to an interface we don't listen on */
static
void
mtk_radio_ext_send_untracked(
    MtkRadioExt* self,
    gint32 req_code,
    MtkRadioExtArgWriteFunc write_args,
    ...)
{
    if (G_LIKELY(self)) {
        const guint serial = mtk_radio_ext_new_req_id();
        GBinderLocalRequest* args;
        GBinderWriter writer;
        va_list va;

        args = gbinder_client_new_request2(self->client, req_code);
        gbinder_local_request_init_writer(args, &writer);
        gbinder_writer_append_int32(&writer, serial);
        va_start(va, write_args);
        write_args(&writer, va);
        va_end(va);
        if (self->aidl) {
            mtk_radio_ext_aidl_end(&writer);
        }
        mtk_radio_ext_call(self, req_code, serial, args, NULL, NULL, NULL);
        gbinder_local_request_unref(args);
    }
}

static
gboolean
mtk_radio_ext_dispatch_at_command(
    MtkRadioExt* self,
    guint32 serial,
    const char* command)
{
    /* Over AIDL it is IMtkRadioExModem that takes AT commands */
    GBinderClient* client = self->aidl ? self->modem_client : self->client;
    const guint code = self->aidl ? MTK_AIDL_MODEM_REQ_SEND_ATCI_REQUEST :
        MTK_RADIO_REQ_SEND_ATCI_REQUEST;
    const gsize len = strlen(command);
    GBinderLocalRequest* req;
    GBinderWriter writer;
    int status;

    if (!client) {
        DBG("No AT command channel");
        return FALSE;
    }

    /* A byte[] takes an int32 length */
    if (len > G_MAXINT32) {
        return FALSE;
    }

    req = gbinder_client_new_request2(client, code);
    gbinder_local_request_init_writer(req, &writer);
    gbinder_writer_append_int32(&writer, serial);
    if (self->aidl) {
        gbinder_writer_append_byte_array(&writer, command, (gint32)len);
        mtk_radio_ext_aidl_end(&writer);
    } else {
        gbinder_writer_append_hidl_vec(&writer, command, strlen(command), 1);
    }

    mtk_radio_ext_log_req(self, client, code, serial);
    status = gbinder_client_transact_sync_oneway(client, code, req);
    if (status != GBINDER_STATUS_OK) {
        DBG("Failed to send AT command %d", status);
    }

    gbinder_local_request_unref(req);
    return status == GBINDER_STATUS_OK;
}

static
MtkRadioExt*
mtk_radio_ext_create(
    GBinderServiceManager* sm,
    GBinderRemoteObject* remote,
    const char* slot)
{
    MtkRadioExt* self = g_object_new(THIS_TYPE, NULL);
    const gint ims_code = MTK_RADIO_REQ_SET_RESPONSE_FUNCTIONS_IMS;
    const gint mtk_code = MTK_RADIO_REQ_SET_RESPONSE_FUNCTIONS_MTK;
    const gint atci_code = MTK_RADIO_REQ_SET_RESPONSE_FUNCTIONS_FOR_ATCI;
    const gint mwi_code = MTK_RADIO_REQ_SET_RESPONSE_FUNCTIONS_MWI;
    GBinderLocalRequest *ims_req, *mtk_req, *atci_req, *mwi_req;
    GBinderWriter ims_writer, mtk_writer, atci_writer, mwi_writer;
    int status = 0;

    self->slot = g_strdup(slot);
    self->client = gbinder_client_new(remote, MTK_RADIO);

    self->ims_response = gbinder_servicemanager_new_local_object(sm,
        MTK_RADIO_IMS_RESPONSE, mtk_radio_ext_response, self);
    self->ims_indication = gbinder_servicemanager_new_local_object(sm,
        MTK_RADIO_IMS_INDICATION, mtk_radio_ext_indication, self);
    self->atci_response = gbinder_servicemanager_new_local_object(sm,
        MTK_RADIO_ATCI_RESPONSE, mtk_radio_ext_atci_response, self);
    self->atci_indication = gbinder_servicemanager_new_local_object(sm,
        MTK_RADIO_ATCI_INDICATION, mtk_radio_ext_atci_indication, self);

    /* IMtkRadioEx:setResponseFunctionsIms */
    ims_req = gbinder_client_new_request2(self->client, ims_code);
    gbinder_local_request_init_writer(ims_req, &ims_writer);
    gbinder_writer_append_local_object(&ims_writer, self->ims_response);
    gbinder_writer_append_local_object(&ims_writer, self->ims_indication);

    mtk_radio_ext_log_req(self, self->client, ims_code, 0 /*serial*/);
    mtk_radio_ext_dump_request(ims_req);
    gbinder_remote_reply_unref(gbinder_client_transact_sync_reply(self->client,
        ims_code, ims_req, &status));

    DBG("setResponseFunctionsIms status %d", status);
    gbinder_local_request_unref(ims_req);

    self->mtk_response = gbinder_servicemanager_new_local_object(sm,
        MTK_RADIO_MTK_RESPONSE, mtk_radio_ext_response, self);
    self->mtk_indication = gbinder_servicemanager_new_local_object(sm,
        MTK_RADIO_MTK_INDICATION, mtk_radio_ext_indication, self);

    /* IMtkRadioEx:setResponseFunctionsMtk */
    mtk_req = gbinder_client_new_request2(self->client, mtk_code);
    gbinder_local_request_init_writer(mtk_req, &mtk_writer);
    gbinder_writer_append_local_object(&mtk_writer, self->mtk_response);
    gbinder_writer_append_local_object(&mtk_writer, self->mtk_indication);

    mtk_radio_ext_log_req(self, self->client, mtk_code, 0 /*serial*/);
    mtk_radio_ext_dump_request(mtk_req);
    gbinder_remote_reply_unref(gbinder_client_transact_sync_reply(self->client,
        mtk_code, mtk_req, &status));

    DBG("setResponseFunctionsMtk status %d", status);
    gbinder_local_request_unref(mtk_req);

    /* IMtkRadioEx:setResponseFunctionsForAtci */
    atci_req = gbinder_client_new_request2(self->client, atci_code);
    gbinder_local_request_init_writer(atci_req, &atci_writer);
    gbinder_writer_append_local_object(&atci_writer, self->atci_response);
    gbinder_writer_append_local_object(&atci_writer, self->atci_indication);

    mtk_radio_ext_log_req(self, self->client, atci_code, 0 /*serial*/);
    mtk_radio_ext_dump_request(atci_req);
    gbinder_remote_reply_unref(gbinder_client_transact_sync_reply(self->client,
        atci_code, atci_req, &status));

    DBG("setResponseFunctionsForAtci status %d", status);
    gbinder_local_request_unref(atci_req);

    /*
     * IMtkRadioEx:setResponseFunctionsMwi, as MediaTek's Wi-Fi calling
     * client does. Without it the modem can't ask where we are, and the
     * RIL has nowhere to send what we asked of it over Wi-Fi.
     */
    self->mwi_response = gbinder_servicemanager_new_local_object(sm,
        MTK_RADIO_MWI_RESPONSE, mtk_radio_ext_response, self);
    self->mwi_indication = gbinder_servicemanager_new_local_object(sm,
        MTK_RADIO_MWI_INDICATION, mtk_radio_ext_mwi_indication, self);
    mwi_req = gbinder_client_new_request2(self->client, mwi_code);
    gbinder_local_request_init_writer(mwi_req, &mwi_writer);
    gbinder_writer_append_local_object(&mwi_writer, self->mwi_response);
    gbinder_writer_append_local_object(&mwi_writer, self->mwi_indication);

    mtk_radio_ext_log_req(self, self->client, mwi_code, 0 /*serial*/);
    mtk_radio_ext_dump_request(mwi_req);
    gbinder_remote_reply_unref(gbinder_client_transact_sync_reply(self->client,
        mwi_code, mwi_req, &status));

    DBG("setResponseFunctionsMwi status %d", status);
    gbinder_local_request_unref(mwi_req);

    /* Initialize D-Bus extension */
    self->dbus = dbus_ext_new(self, slot, mtk_radio_ext_dispatch_at_command);
    if (!self->dbus) {
        DBG("Failed to initialize D-Bus extension for slot %s", slot);
    }

    return self;
}

/* Taken and modified from ofono-binder-plugin's binder_sms.c */

static
void
mtk_ims_sms_gsm_message(
    GBinderWriter* writer,
    RadioGsmSmsMessage* msg,
    const unsigned char* pdu,
    int tpdu_len,
    const GBinderParent* parent)
{
    char* tpdu;
    guint msg_index;

    binder_copy_hidl_string(writer, &msg->smscPdu, NULL);

    /* PDU is sent as an ASCII hex string */
    msg->pdu.len = tpdu_len * 2;
    tpdu = gbinder_writer_malloc(writer, msg->pdu.len + 1);
    ofono_encode_hex(pdu, tpdu_len, tpdu);
    msg->pdu.data.str = tpdu;
    DBG("PDU: %s", tpdu);

    /* Write GsmSmsMessage and its strings */
    msg_index = gbinder_writer_append_buffer_object_with_parent(writer,
        msg, sizeof(*msg), parent);
    binder_append_hidl_string_data(writer, msg, smscPdu, msg_index);
    binder_append_hidl_string_data(writer, msg, pdu, msg_index);
}

static
void
mtk_ims_sms_ims_message(
    GBinderWriter* writer,
    const unsigned char* pdu,
    int tpdu_len)
{
    RadioImsSmsMessage* ims = gbinder_writer_new0(writer, RadioImsSmsMessage);
    RadioGsmSmsMessage* gsm = gbinder_writer_new0(writer, RadioGsmSmsMessage);
    GBinderParent p;

    ims->tech = RADIO_TECH_FAMILY_3GPP2;
    ims->gsmMessage.count = 1;
    ims->gsmMessage.data.ptr = gsm;
    ims->gsmMessage.owns_buffer = TRUE;

    p.index = gbinder_writer_append_buffer_object(writer, ims, sizeof(*ims));
    p.offset = G_STRUCT_OFFSET(RadioImsSmsMessage, cdmaMessage.data.ptr);
    gbinder_writer_append_buffer_object_with_parent(writer, NULL, 0, &p);

    p.offset = G_STRUCT_OFFSET(RadioImsSmsMessage, gsmMessage.data.ptr);
    mtk_ims_sms_gsm_message(writer, gsm, pdu, tpdu_len, &p);
}

/*
 * sendImsSmsEx(int serial, ImsSmsMessage message, int clientId), the way
 * MediaTek's MtkRadioExImsProxy builds it for a GSM PDU:
 *
 * parcelable ImsSmsMessage {
 *     int tech;                      0, 3GPP
 *     boolean retry;
 *     int messageRef;
 *     CdmaSmsMessage[] cdmaMessage;  none
 *     GsmSmsMessage[] gsmMessage;    one: { String smscPdu; String pdu; }
 * }
 */
static
void
mtk_ims_sms_aidl_message(
    GBinderWriter* writer,
    const unsigned char* pdu,
    gsize tpdu_len)
{
    GBinderWriter msg, gsm;
    char* tpdu = g_malloc(tpdu_len * 2 + 1);

    /* The PDU is sent as an ASCII hex string */
    ofono_encode_hex(pdu, tpdu_len, tpdu);
    DBG("PDU: %s", tpdu);

    gbinder_writer_start_parcelable(writer, &msg);
    gbinder_writer_append_int32(&msg, 0);
    gbinder_writer_append_bool(&msg, FALSE);
    gbinder_writer_append_int32(&msg, 0);
    gbinder_writer_append_int32(&msg, 0);
    gbinder_writer_append_int32(&msg, 1);
    gbinder_writer_start_parcelable(&msg, &gsm);
    gbinder_writer_append_string16(&gsm, "");
    gbinder_writer_append_string16(&gsm, tpdu);
    gbinder_writer_finish_parcelable(&gsm);
    gbinder_writer_finish_parcelable(&msg);
    g_free(tpdu);
}

/*==========================================================================*
 * API
 *==========================================================================*/

MtkRadioExt*
mtk_radio_ext_new(
    const char* dev,
    const char* slot)
{
    MtkRadioExt* self = NULL;
    GBinderServiceManager* sm = gbinder_servicemanager_new(dev);

    if (sm) {
        char* fqname = g_strconcat(MTK_RADIO, "/", slot, NULL);
        GBinderRemoteObject* obj = /* autoreleased */
            gbinder_servicemanager_get_service_sync(sm, fqname, NULL);

        if (obj) {
            DBG("Connected to %s", fqname);
            self = mtk_radio_ext_create(sm, obj, slot);
        } else {
            DBG("Failed to connect to %s", fqname);
        }

        g_free(fqname);
        gbinder_servicemanager_unref(sm);
    }

    return self;
}

/* An AIDL callback object; the vendor's services take vintf-stable ones */
static
GBinderLocalObject*
mtk_radio_ext_aidl_object(
    MtkRadioExt* self,
    GBinderServiceManager* sm,
    const char* iface,
    GBinderLocalTransactFunc handler)
{
    GBinderLocalObject* obj = gbinder_servicemanager_new_local_object(sm,
        iface, handler, self);

    gbinder_local_object_set_stability(obj, GBINDER_STABILITY_VINTF);
    return obj;
}

/* setResponseFunctions* over AIDL: a response and an indication object */
static
int
mtk_radio_ext_aidl_set_callbacks(
    MtkRadioExt* self,
    GBinderClient* client,
    gint32 code,
    GBinderLocalObject* response,
    GBinderLocalObject* indication)
{
    GBinderLocalRequest* req = gbinder_client_new_request2(client, code);
    GBinderWriter writer;
    int status = 0;

    gbinder_local_request_init_writer(req, &writer);
    gbinder_writer_append_local_object(&writer, response);
    gbinder_writer_append_local_object(&writer, indication);
    mtk_radio_ext_log_req(self, client, code, 0 /*serial*/);
    mtk_radio_ext_dump_request(req);
    gbinder_remote_reply_unref(gbinder_client_transact_sync_reply(client,
        code, req, &status));
    gbinder_local_request_unref(req);
    return status;
}

static
MtkRadioExt*
mtk_radio_ext_create_aidl(
    GBinderServiceManager* sm,
    GBinderRemoteObject* ims,
    GBinderRemoteObject* voice,
    GBinderRemoteObject* modem,
    const char* slot)
{
    MtkRadioExt* self = g_object_new(THIS_TYPE, NULL);
    const gint32 report_code = MTK_AIDL_IMS_REQ_SET_IMS_REGISTRATION_REPORT;
    const guint serial = mtk_radio_ext_new_req_id();
    GBinderLocalRequest* req;
    GBinderWriter writer;
    int status;

    self->aidl = TRUE;
    self->slot = g_strdup(slot);
    self->client = gbinder_client_new(ims, MTK_AIDL_IMS);
    self->voice_client = gbinder_client_new(voice, MTK_AIDL_VOICE);

    /* IMtkRadioExIms:setResponseFunctionsMtk */
    self->ims_response = mtk_radio_ext_aidl_object(self, sm,
        MTK_AIDL_IMS_RESPONSE, mtk_radio_ext_aidl_response);
    self->ims_indication = mtk_radio_ext_aidl_object(self, sm,
        MTK_AIDL_IMS_INDICATION, mtk_radio_ext_aidl_indication);
    status = mtk_radio_ext_aidl_set_callbacks(self, self->client,
        MTK_AIDL_IMS_REQ_SET_RESPONSE_FUNCTIONS_MTK,
        self->ims_response, self->ims_indication);
    DBG("%s: IMtkRadioExIms setResponseFunctionsMtk status %d", slot, status);

    /* IMtkRadioExIms:setResponseFunctionsMwi, for Wi-Fi calling */
    self->mwi_response = mtk_radio_ext_aidl_object(self, sm,
        MTK_AIDL_MWI_RESPONSE, mtk_radio_ext_aidl_response);
    self->mwi_indication = mtk_radio_ext_aidl_object(self, sm,
        MTK_AIDL_MWI_INDICATION, mtk_radio_ext_aidl_indication);
    status = mtk_radio_ext_aidl_set_callbacks(self, self->client,
        MTK_AIDL_IMS_REQ_SET_RESPONSE_FUNCTIONS_MWI,
        self->mwi_response, self->mwi_indication);
    DBG("%s: IMtkRadioExIms setResponseFunctionsMwi status %d", slot, status);

    /* IMtkRadioExVoice:setResponseFunctionsMtkIms, as the IMS client */
    self->mtk_response = mtk_radio_ext_aidl_object(self, sm,
        MTK_AIDL_VOICE_RESPONSE, mtk_radio_ext_aidl_response);
    self->mtk_indication = mtk_radio_ext_aidl_object(self, sm,
        MTK_AIDL_VOICE_INDICATION, mtk_radio_ext_aidl_indication);
    status = mtk_radio_ext_aidl_set_callbacks(self, self->voice_client,
        MTK_AIDL_VOICE_REQ_SET_RESPONSE_FUNCTIONS_MTK_IMS,
        self->mtk_response, self->mtk_indication);
    DBG("%s: IMtkRadioExVoice setResponseFunctionsMtkIms status %d", slot,
        status);

    /* IMtkRadioExModem:setResponseFunctionsForAtci, for AT commands */
    if (modem) {
        self->modem_client = gbinder_client_new(modem, MTK_AIDL_MODEM);
        self->atci_response = mtk_radio_ext_aidl_object(self, sm,
            MTK_AIDL_ATCI_RESPONSE, mtk_radio_ext_aidl_atci_response);
        self->atci_indication = mtk_radio_ext_aidl_object(self, sm,
            MTK_AIDL_ATCI_INDICATION, mtk_radio_ext_aidl_indication);
        status = mtk_radio_ext_aidl_set_callbacks(self, self->modem_client,
            MTK_AIDL_MODEM_REQ_SET_RESPONSE_FUNCTIONS_FOR_ATCI,
            self->atci_response, self->atci_indication);
        DBG("%s: IMtkRadioExModem setResponseFunctionsForAtci status %d",
            slot, status);
    }

    /*
     * Registration reports, which MediaTek's IMS service asks for once
     * it has registered its callbacks. Nothing waits for the answer.
     */
    req = gbinder_client_new_request2(self->client, report_code);
    gbinder_local_request_init_writer(req, &writer);
    gbinder_writer_append_int32(&writer, serial);
    mtk_radio_ext_aidl_end(&writer);
    mtk_radio_ext_call(self, report_code, serial, req, NULL, NULL, NULL);
    gbinder_local_request_unref(req);

    self->dbus = dbus_ext_new(self, slot, mtk_radio_ext_dispatch_at_command);
    if (!self->dbus) {
        DBG("Failed to initialize D-Bus extension for slot %s", slot);
    }
    return self;
}

/*
 * Over AIDL. The services are at <iface>/<instance> (slotN), while slot
 * (imsSlotN) names the extension, as it does over HIDL.
 */
MtkRadioExt*
mtk_radio_ext_new_aidl(
    const char* dev,
    const char* slot,
    const char* instance)
{
    MtkRadioExt* self = NULL;
    GBinderServiceManager* sm = gbinder_servicemanager_new(dev);

    if (sm) {
        char* ims_name = g_strconcat(MTK_AIDL_IMS, "/", instance, NULL);
        char* voice_name = g_strconcat(MTK_AIDL_VOICE, "/", instance, NULL);
        char* modem_name = g_strconcat(MTK_AIDL_MODEM, "/", instance, NULL);
        GBinderRemoteObject* ims = /* autoreleased */
            gbinder_servicemanager_get_service_sync(sm, ims_name, NULL);
        GBinderRemoteObject* voice = ims ? /* autoreleased */
            gbinder_servicemanager_get_service_sync(sm, voice_name, NULL) :
            NULL;
        GBinderRemoteObject* modem = voice ? /* autoreleased */
            gbinder_servicemanager_get_service_sync(sm, modem_name, NULL) :
            NULL;

        if (ims && voice) {
            DBG("Connected to %s and %s%s", ims_name, voice_name,
                modem ? ", with AT commands" : "");
            self = mtk_radio_ext_create_aidl(sm, ims, voice, modem, slot);
        } else {
            DBG("Failed to connect to %s", ims ? voice_name : ims_name);
        }

        g_free(ims_name);
        g_free(voice_name);
        g_free(modem_name);
        gbinder_servicemanager_unref(sm);
    }

    return self;
}

MtkRadioExt*
mtk_radio_ext_ref(
    MtkRadioExt* self)
{
    if (G_LIKELY(self)) {
        g_object_ref(self);
    }
    return self;
}

void
mtk_radio_ext_unref(
    MtkRadioExt* self)
{
    if (G_LIKELY(self)) {
        g_object_unref(self);
    }
}

void
mtk_radio_ext_cancel(
    MtkRadioExt* self,
    guint id)
{
    if (G_LIKELY(self) && G_LIKELY(id)) {
        g_hash_table_remove(self->requests, KEY(id));
    }
}

static
void
mtk_radio_ext_set_enabled_args(
    GBinderWriter* args,
    va_list va)
{
    gbinder_writer_append_bool(args, va_arg(va, gboolean));
}

static
void
mtk_radio_ext_set_ims_cfg_args(
    GBinderWriter* args,
    va_list va);

/*
 * AIDL has no setImsEnable: MediaTek's IMS service switches IMS with
 * setImscfg instead, whose last flag is IMS itself (triggerSendCfg and
 * triggerSendCfgForDisableIms in ImsConfigUtils), and these modems set it up
 * on their own from there (ro.vendor.md_auto_setup_ims). VoWiFi is only
 * asked for where there is a Wi-Fi interface to offer it over.
 */
guint
mtk_radio_ext_set_enabled(
    MtkRadioExt* self,
    gboolean enabled,
    gboolean vowifi,
    MtkRadioExtResultFunc complete,
    GDestroyNotify destroy,
    void* user_data)
{
    if (MTK_AIDL(self)) {
        return mtk_radio_ext_result_request_submit(self, FALSE,
            MTK_AIDL_IMS_REQ_SET_IMS_CFG,
            MTK_AIDL_IMS_RESP_SET_IMS_CFG,
            mtk_radio_ext_set_ims_cfg_args,
            complete, destroy, user_data,
            enabled, FALSE, enabled && vowifi, FALSE, enabled, enabled);
    }
    return mtk_radio_ext_result_request_submit(self, FALSE,
        MTK_RADIO_REQ_SET_IMS_ENABLED,
        IMS_RADIO_RESP_SET_IMS_ENABLED,
        mtk_radio_ext_set_enabled_args,
        complete, destroy, user_data,
        enabled);
}

static
void
mtk_radio_ext_set_ims_cfg_feature_value_args(
    GBinderWriter* args,
    va_list va)
{
    // featureId
    gbinder_writer_append_int32(args, va_arg(va, guint32));
    // network
    gbinder_writer_append_int32(args, va_arg(va, guint32));
    // value
    gbinder_writer_append_int32(args, va_arg(va, guint32));
    // isLast
    gbinder_writer_append_int32(args, va_arg(va, guint32));
}

guint
mtk_radio_ext_set_ims_cfg_feature_value(
    MtkRadioExt* self,
    guint32 feature_id,
    guint32 network,
    guint32 value,
    guint32 is_last,
    MtkRadioExtResultFunc complete,
    GDestroyNotify destroy,
    void* user_data)
{
    const gboolean aidl = MTK_AIDL(self);

    return mtk_radio_ext_result_request_submit(self, FALSE,
        aidl ? MTK_AIDL_IMS_REQ_SET_IMS_CFG_FEATURE_VALUE :
        MTK_RADIO_REQ_SET_IMS_CFG_FEATURE_VALUE,
        aidl ? MTK_AIDL_IMS_RESP_SET_IMS_CFG_FEATURE_VALUE :
        IMS_RADIO_RESP_SET_IMS_CFG_FEATURE_VALUE,
        mtk_radio_ext_set_ims_cfg_feature_value_args,
        complete, destroy, user_data,
        feature_id, network, value, is_last);
}

static
void
mtk_radio_ext_set_ims_cfg_args(
    GBinderWriter* args,
    va_list va)
{
    // volteEnable
    gbinder_writer_append_bool(args, va_arg(va, gboolean));
    // vilteEnable
    gbinder_writer_append_bool(args, va_arg(va, gboolean));
    // vowifiEnable
    gbinder_writer_append_bool(args, va_arg(va, gboolean));
    // viwifiEnable
    gbinder_writer_append_bool(args, va_arg(va, gboolean));
    // smsEnable
    gbinder_writer_append_bool(args, va_arg(va, gboolean));
    // eimsEnable
    gbinder_writer_append_bool(args, va_arg(va, gboolean));
}

/*
    Note: currently unused in favor of setImsCfgFeatureValue request,
    but keept in case it's needed again.

    From analyzing MtkImsService, it is used only during emergency calls
    and sends the AT+EIMS command to modem directly, temporary overriding
    the IMS settings.

    In normal mode, MTK RIL would eventually send another AT+EIMS command
    with the settings stored in properties, effectively overwriting
    the values set using setImsCfg.
 */
guint
mtk_radio_ext_set_ims_cfg(
    MtkRadioExt* self,
    gboolean volte_enable,
    gboolean vilte_enable,
    gboolean vowifi_enable,
    gboolean viwifi_enable,
    gboolean sms_enable,
    gboolean eims_enable,
    MtkRadioExtResultFunc complete,
    GDestroyNotify destroy,
    void* user_data)
{
    const gboolean aidl = MTK_AIDL(self);

    return mtk_radio_ext_result_request_submit(self, FALSE,
        aidl ? MTK_AIDL_IMS_REQ_SET_IMS_CFG : MTK_RADIO_REQ_SET_IMS_CFG,
        aidl ? MTK_AIDL_IMS_RESP_SET_IMS_CFG : IMS_RADIO_RESP_SET_IMS_CFG,
        mtk_radio_ext_set_ims_cfg_args,
        complete, destroy, user_data,
        volte_enable, vilte_enable, vowifi_enable,
        viwifi_enable, sms_enable, eims_enable);
}

/*
 * A HIDL string only points at its text, which goes out from another
 * thread once the call has returned: the request keeps its own copy.
 */
static
const char*
mtk_radio_ext_writer_strdup(
    GBinderWriter* args,
    const char* str)
{
    return gbinder_writer_strdup(args, str ? str : "");
}

static
void
mtk_radio_ext_set_wifi_enabled_args(
    GBinderWriter* args,
    va_list va)
{
    // ifname
    gbinder_writer_append_hidl_string(args,
        mtk_radio_ext_writer_strdup(args, va_arg(va, const char*)));
    // isWifiEnabled
    gbinder_writer_append_int32(args, va_arg(va, guint32));
    // WIFI_ENABLE_CAUSE, named isFlightModeOn in the interface
    gbinder_writer_append_int32(args, va_arg(va, guint32));
}

static
void
mtk_radio_ext_aidl_set_wifi_enabled_args(
    GBinderWriter* args,
    va_list va)
{
    // ifname
    gbinder_writer_append_string16(args, va_arg(va, const char*));
    // isWifiEnabled
    gbinder_writer_append_int32(args, va_arg(va, guint32));
    // WIFI_ENABLE_CAUSE, named isFlightModeOn in the interface
    gbinder_writer_append_int32(args, va_arg(va, guint32));
}

void
mtk_radio_ext_set_wifi_enabled(
    MtkRadioExt* self,
    const char* ifname,
    gboolean wifi_on)
{
    /*
     * The last value is not a flight mode flag, whatever the interface
     * calls it: without WIFI_ENABLE_CAUSE_SEND_WIFI the RIL keeps the Wi-Fi
     * state to itself, and the modem never hears that Wi-Fi is up. We
     * know nothing of airplane mode, so leave that out.
     */
    const guint32 cause = WIFI_ENABLE_CAUSE_SEND_WIFI |
        (wifi_on ? WIFI_ENABLE_CAUSE_WIFI_ON : 0);
    const guint32 enabled = wifi_on ? 1 : 0;

    /* The answer goes to IMwiRadioResponse, and only to the log */
    if (MTK_AIDL(self)) {
        mtk_radio_ext_send_untracked(self, MTK_AIDL_IMS_REQ_SET_WIFI_ENABLED,
            mtk_radio_ext_aidl_set_wifi_enabled_args,
            ifname, enabled, cause);
    } else {
        mtk_radio_ext_send_untracked(self, MTK_RADIO_REQ_SET_WIFI_ENABLED,
            mtk_radio_ext_set_wifi_enabled_args,
            ifname, enabled, cause);
    }
}

/* A vec<string> over HIDL, a String[] over AIDL */
static
void
mtk_radio_ext_strings_args(
    GBinderWriter* args,
    va_list va)
{
    const char* const* data = va_arg(va, const char* const*);
    const guint count = va_arg(va, guint);

    if (va_arg(va, gboolean)) {
        mtk_radio_ext_aidl_append_strings(args, data, count);
    } else {
        const char** copy = gbinder_writer_malloc(args,
            count * sizeof(copy[0]));
        guint i;

        for (i = 0; i < count; i++) {
            copy[i] = mtk_radio_ext_writer_strdup(args, data[i]);
        }
        gbinder_writer_append_hidl_string_vec(args, copy, count);
    }
}

static
void
mtk_radio_ext_send_strings(
    MtkRadioExt* self,
    gint32 hidl_code,
    gint32 aidl_code,
    const char* const* data,
    guint count)
{
    if (G_LIKELY(self)) {
        mtk_radio_ext_send_untracked(self, self->aidl ? aidl_code : hidl_code,
            mtk_radio_ext_strings_args, data, count, self->aidl);
    }
}

/* Ints, the same either way */
static
void
mtk_radio_ext_ints_args(
    GBinderWriter* args,
    va_list va)
{
    const guint count = va_arg(va, guint);
    guint i;

    for (i = 0; i < count; i++) {
        gbinder_writer_append_int32(args, va_arg(va, gint32));
    }
}

void
mtk_radio_ext_set_wifi_ip_address(
    MtkRadioExt* self,
    const char* iface,
    const char* ipv4_addr,
    guint32 ipv4_prefix_len,
    const char* ipv4_gateway,
    guint32 dns_count,
    const char* dns_servers)
{
    char prefix_len[16];
    char count[16];
    const char* data[9];

    snprintf(prefix_len, sizeof(prefix_len), "%u", ipv4_prefix_len);
    snprintf(count, sizeof(count), "%u", dns_count);

    /*
     * ifname, IPv4 and IPv6 address, their prefix lengths and gateways,
     * how many DNS servers and which, with "," between them. Nothing of
     * IPv6: we don't follow it.
     */
    data[0] = iface;
    data[1] = ipv4_addr ? ipv4_addr : "";
    data[2] = "";
    data[3] = prefix_len;
    data[4] = "";
    data[5] = ipv4_gateway ? ipv4_gateway : "";
    data[6] = "";
    data[7] = count;
    data[8] = dns_servers ? dns_servers : "";

    DBG("ifName: %s, ipv4Addr: %s, ipv4PrefixLen: %s, ipv4Gateway: %s, "
        "dnsCount: %s, dnsServers: %s", data[0], data[1], data[3], data[5],
        data[7], data[8]);
    mtk_radio_ext_send_strings(self, MTK_RADIO_REQ_SET_WIFI_IP_ADDRESS,
        MTK_AIDL_IMS_REQ_SET_WIFI_IP_ADDRESS, data, G_N_ELEMENTS(data));
}

void
mtk_radio_ext_set_wifi_associated(
    MtkRadioExt* self,
    const char* ifname,
    gboolean associated,
    const char* ssid,
    const char* bssid,
    guint mtu,
    const char* mac)
{
    char* hex = NULL;
    char* ap = NULL;
    char* ue = mac ? g_ascii_strdown(mac, -1) : NULL;
    char mtu_text[16];
    const char* data[7];

    /*
     * As MediaTek's Wi-Fi calling client fills it: ifname, associated,
     * the SSID in hex, the access point's MAC address, the MTU, our own
     * MAC address, and the connection state (1: connected). The MAC
     * addresses in lower case, as Android has them.
     */
    if (associated) {
        GString* buf = g_string_new(NULL);
        const char* p;

        for (p = ssid ? ssid : ""; *p; p++) {
            g_string_append_printf(buf, "%02x", (guint8)*p);
        }
        hex = g_string_free(buf, FALSE);
        ap = bssid ? g_ascii_strdown(bssid, -1) : NULL;
        snprintf(mtu_text, sizeof(mtu_text), "%u", mtu);
    } else {
        snprintf(mtu_text, sizeof(mtu_text), "0");
    }

    data[0] = ifname;
    data[1] = associated ? "1" : "0";
    data[2] = hex ? hex : "";
    data[3] = ap ? ap : "";
    data[4] = mtu_text;
    data[5] = ue ? ue : "";
    data[6] = associated ? "1" : "0";

    DBG("%s %s ssid %s ap %s mtu %s mac %s", data[0], associated ?
        "associated" : "not associated", data[2], data[3], data[4], data[5]);
    mtk_radio_ext_send_strings(self, MTK_RADIO_REQ_SET_WIFI_ASSOCIATED,
        MTK_AIDL_IMS_REQ_SET_WIFI_ASSOCIATED, data, G_N_ELEMENTS(data));
    g_free(hex);
    g_free(ap);
    g_free(ue);
}

void
mtk_radio_ext_set_wifi_signal_level(
    MtkRadioExt* self,
    gint32 rssi)
{
    /*
     * The RSSI, and an SNR that we don't know of. The RIL turns an SNR
     * of 60 into "unknow" for the modem, the way Android sends it; 0
     * would be taken as a real, hopeless SNR.
     */
    if (G_LIKELY(self)) {
        mtk_radio_ext_send_untracked(self, self->aidl ?
            MTK_AIDL_IMS_REQ_SET_WIFI_SIGNAL_LEVEL :
            MTK_RADIO_REQ_SET_WIFI_SIGNAL_LEVEL,
            mtk_radio_ext_ints_args, 2, rssi, (gint32)MTK_WIFI_SNR_UNKNOWN);
    }
}

void
mtk_radio_ext_set_wfc_profile(
    MtkRadioExt* self,
    guint preference)
{
    if (G_LIKELY(self)) {
        mtk_radio_ext_send_untracked(self, self->aidl ?
            MTK_AIDL_IMS_REQ_SET_WFC_PROFILE : MTK_RADIO_REQ_SET_WFC_PROFILE,
            mtk_radio_ext_ints_args, 1, (gint32)preference);
    }
}

void
mtk_radio_ext_set_location_info(
    MtkRadioExt* self,
    const char* account_id,
    const char* broadcast_flag,
    const char* country)
{
    /*
     * accountId, broadcastFlag, latitude, longitude, accuracy, method,
     * city, state, zip, countryCode, ueWlanMac, confidence, altitude, and
     * the major, minor and vertical axis accuracies
     */
    const char* info[MTK_LOCATION_INFO_COUNT] = {
        account_id ? account_id : "0", broadcast_flag ? broadcast_flag : "0",
        "0.0", "0.0", "0.0", "", "", "", "", country ? country : "", "", "0",
        "0.0", "0.0", "0.0", "0.0"
    };

    DBG("%s: country %s", self ? self->slot : "", info[9]);
    mtk_radio_ext_send_strings(self, MTK_RADIO_REQ_SET_LOCATION_INFO,
        MTK_AIDL_IMS_REQ_SET_LOCATION_INFO, info, G_N_ELEMENTS(info));
}

static
void
mtk_radio_ext_hangup_all_args(
    GBinderWriter* args,
    va_list va)
{
}

guint
mtk_radio_ext_hangup_all(
    MtkRadioExt* self,
    MtkRadioExtResultFunc complete,
    GDestroyNotify destroy,
    void* user_data)
{
    const gboolean aidl = MTK_AIDL(self);

    return mtk_radio_ext_result_request_submit(self, TRUE,
        aidl ? MTK_AIDL_VOICE_REQ_HANGUP_ALL : MTK_RADIO_REQ_HANGUP_ALL,
        aidl ? MTK_AIDL_VOICE_RESP_HANGUP_ALL : IMS_RADIO_RESP_HANGUP_ALL,
        mtk_radio_ext_hangup_all_args,
        complete, destroy, user_data);
}

guint
mtk_radio_ext_send_ims_sms_ex(
    MtkRadioExt* self,
    const char* smsc,
    const void* pdu,
    gsize pdu_len,
    MtkRadioExtSmsResultFunc complete,
    GDestroyNotify destroy,
    void* user_data)
{
    if (G_LIKELY(self)) {
        const gboolean aidl = self->aidl;
        const guint code = aidl ? MTK_AIDL_IMS_REQ_SEND_IMS_SMS_EX :
            MTK_RADIO_REQ_SEND_IMS_SMS_EX;
        const guint resp_code = aidl ? MTK_AIDL_IMS_RESP_SEND_IMS_SMS_EX :
            IMS_RADIO_RESP_SEND_IMS_SMS_EX;
        GBinderClient* client = self->client;
        GBinderLocalRequest* args = gbinder_client_new_request2(client, code);
        GBinderWriter writer;
        MtkRadioExtSmsResultRequest* req =
            mtk_radio_ext_sms_result_request_new(self, resp_code,
                complete, destroy, user_data);
        const guint req_id = req->base.id;

        gbinder_local_request_init_writer(args, &writer);
        gbinder_writer_append_int32(&writer, req_id);

        /* The PDU is the TPDU alone, the SMSC isn't part of it */
        if (aidl) {
            mtk_ims_sms_aidl_message(&writer, pdu, pdu_len);
            mtk_radio_ext_aidl_end(&writer);
        } else {
            mtk_ims_sms_ims_message(&writer, pdu, pdu_len);
        }

        /* Submit the request */
        mtk_radio_ext_submit_request(&req->base, code, req_id, args);
        gbinder_local_request_unref(args);
        if (req->base.tx) {
            /* Success */
            return req_id;
        }

        /* The caller cleans up after a failure, don't do it twice */
        req->base.destroy = NULL;
        g_hash_table_remove(self->requests, KEY(req_id));
    }
    return 0;
}

void
mtk_radio_ext_remove_handler(
    MtkRadioExt* self,
    gulong id)
{
    if (G_LIKELY(self) && G_LIKELY(id)) {
        g_signal_handler_disconnect(self, id);
    }
}

static
void
mtk_radio_ext_ack_sms_args(
    GBinderWriter* args,
    va_list va)
{
    gbinder_writer_append_bool(args, va_arg(va, gboolean));
    gbinder_writer_append_int32(args, va_arg(va, gint32));
}

void
mtk_radio_ext_ack_sms_status_report(
    MtkRadioExt* self,
    gboolean ok)
{
    /* acknowledgeLastIncomingGsmSmsEx(serial, success, cause) */
    mtk_radio_ext_send_untracked(self, MTK_AIDL(self) ?
        MTK_AIDL_IMS_REQ_ACKNOWLEDGE_LAST_INCOMING_GSM_SMS_EX :
        MTK_RADIO_REQ_ACKNOWLEDGE_LAST_INCOMING_GSM_SMS_EX,
        mtk_radio_ext_ack_sms_args, ok, ok ? RADIO_SMS_ACK_FAIL_NONE :
        RADIO_SMS_ACK_FAIL_UNSPECIFIED_ERROR);
}

gulong
mtk_radio_ext_add_sms_status_report_handler(
    MtkRadioExt* self,
    MtkRadioExtSmsReportFunc handler,
    void* user_data)
{
    return (G_LIKELY(self) && G_LIKELY(handler)) ? g_signal_connect(self,
        SIGNAL_SMS_STATUS_REPORT_NAME, G_CALLBACK(handler), user_data) : 0;
}

void
mtk_radio_ext_ack_incoming_sms(
    MtkRadioExt* self,
    gboolean ok)
{
    /* The same acknowledgeLastIncomingGsmSmsEx takes either kind */
    mtk_radio_ext_ack_sms_status_report(self, ok);
}

gulong
mtk_radio_ext_add_new_sms_handler(
    MtkRadioExt* self,
    MtkRadioExtSmsIncomingFunc handler,
    void* user_data)
{
    return (G_LIKELY(self) && G_LIKELY(handler)) ? g_signal_connect(self,
        SIGNAL_NEW_SMS_NAME, G_CALLBACK(handler), user_data) : 0;
}

gulong
mtk_radio_ext_add_ims_reg_status_handler(
    MtkRadioExt* self,
    MtkRadioExtImsRegStatusFunc handler,
    void* user_data)
{
    return (G_LIKELY(self) && G_LIKELY(handler)) ? g_signal_connect(self,
        SIGNAL_IMS_REG_STATUS_CHANGED_NAME, G_CALLBACK(handler), user_data) : 0;
}

gulong
mtk_radio_ext_add_ims_registration_info_handler(
    MtkRadioExt* self,
    MtkRadioExtImsRegistrationInfoFunc handler,
    void* user_data)
{
    return (G_LIKELY(self) && G_LIKELY(handler)) ? g_signal_connect(self,
        SIGNAL_IMS_REGISTRATION_INFO_CHANGED_NAME, G_CALLBACK(handler), user_data) : 0;
}

gulong
mtk_radio_ext_add_call_info_handler(
    MtkRadioExt* self,
    MtkRadioExtCallInfoFunc handler,
    void* user_data)
{
    return (G_LIKELY(self) && G_LIKELY(handler)) ? g_signal_connect(self,
        SIGNAL_CALL_INFO_NAME, G_CALLBACK(handler), user_data) : 0;
}

gulong
mtk_radio_ext_add_location_request_handler(
    MtkRadioExt* self,
    MtkRadioExtLocationRequestFunc handler,
    void* user_data)
{
    return (G_LIKELY(self) && G_LIKELY(handler)) ? g_signal_connect(self,
        SIGNAL_LOCATION_REQUEST_NAME, G_CALLBACK(handler), user_data) : 0;
}

gulong
mtk_radio_ext_add_rssi_thresholds_handler(
    MtkRadioExt* self,
    MtkRadioExtRssiThresholdsFunc handler,
    void* user_data)
{
    return (G_LIKELY(self) && G_LIKELY(handler)) ? g_signal_connect(self,
        SIGNAL_RSSI_THRESHOLDS_NAME, G_CALLBACK(handler), user_data) : 0;
}

/*==========================================================================*
 * Internals
 *==========================================================================*/

static
void
mtk_radio_ext_finalize(
    GObject* object)
{
    MtkRadioExt* self = THIS(object);

    dbus_ext_free(self->dbus);

    /* Pending requests need the client to cancel their transactions */
    g_hash_table_destroy(self->requests);

    /* These point back at us, nothing may reach us through them anymore */
    gbinder_local_object_drop(self->ims_response);
    gbinder_local_object_drop(self->ims_indication);
    gbinder_local_object_drop(self->mtk_response);
    gbinder_local_object_drop(self->mtk_indication);
    gbinder_local_object_drop(self->atci_response);
    gbinder_local_object_drop(self->atci_indication);
    gbinder_local_object_drop(self->mwi_response);
    gbinder_local_object_drop(self->mwi_indication);
    gbinder_client_unref(self->client);
    gbinder_client_unref(self->voice_client);
    gbinder_client_unref(self->modem_client);
    gutil_idle_pool_destroy(self->pool);
    g_free(self->slot);
    G_OBJECT_CLASS(PARENT_CLASS)->finalize(object);
}

static
void
mtk_radio_ext_init(
    MtkRadioExt* self)
{
    self->pool = gutil_idle_pool_new();
    self->requests = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
        mtk_radio_ext_request_destroy);
}

static
void
mtk_radio_ext_class_init(
    MtkRadioExtClass* klass)
{
    G_OBJECT_CLASS(klass)->finalize = mtk_radio_ext_finalize;
    mtk_radio_ext_signals[SIGNAL_IMS_REG_STATUS_CHANGED] =
        g_signal_new(SIGNAL_IMS_REG_STATUS_CHANGED_NAME, G_OBJECT_CLASS_TYPE(klass),
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE,
            1, G_TYPE_UINT);
    mtk_radio_ext_signals[SIGNAL_IMS_REGISTRATION_INFO_CHANGED] =
        g_signal_new(SIGNAL_IMS_REGISTRATION_INFO_CHANGED_NAME, G_OBJECT_CLASS_TYPE(klass),
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE,
            2, G_TYPE_INT, G_TYPE_INT);
    mtk_radio_ext_signals[SIGNAL_CALL_INFO] =
        g_signal_new(SIGNAL_CALL_INFO_NAME, G_OBJECT_CLASS_TYPE(klass),
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE,
            4, G_TYPE_UINT, G_TYPE_UINT, G_TYPE_UINT, G_TYPE_STRING);
    mtk_radio_ext_signals[SIGNAL_SMS_STATUS_REPORT] =
        g_signal_new(SIGNAL_SMS_STATUS_REPORT_NAME, G_OBJECT_CLASS_TYPE(klass),
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE,
            2, G_TYPE_POINTER, G_TYPE_UINT);
    mtk_radio_ext_signals[SIGNAL_NEW_SMS] =
        g_signal_new(SIGNAL_NEW_SMS_NAME, G_OBJECT_CLASS_TYPE(klass),
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE,
            2, G_TYPE_POINTER, G_TYPE_UINT);
    mtk_radio_ext_signals[SIGNAL_LOCATION_REQUEST] =
        g_signal_new(SIGNAL_LOCATION_REQUEST_NAME, G_OBJECT_CLASS_TYPE(klass),
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE,
            2, G_TYPE_STRING, G_TYPE_STRING);
    mtk_radio_ext_signals[SIGNAL_RSSI_THRESHOLDS] =
        g_signal_new(SIGNAL_RSSI_THRESHOLDS_NAME, G_OBJECT_CLASS_TYPE(klass),
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE,
            3, G_TYPE_BOOLEAN, G_TYPE_POINTER, G_TYPE_UINT);
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
