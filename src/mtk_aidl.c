/*
 *  oFono - Open Source Telephony - binder based adaptation MTK plugin
 *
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

#include "mtk_aidl.h"

#include <string.h>

#define ALIGN4(n) (((n) + 3) & ~(gsize)3)

static
gsize
mtk_aidl_remaining(
    const MtkAidlParcel* parcel)
{
    return parcel->size - parcel->pos;
}

void
mtk_aidl_parcel_init(
    MtkAidlParcel* parcel,
    const void* data,
    gsize size)
{
    parcel->data = data;
    parcel->size = data ? size : 0;
    parcel->pos = 0;
}

gboolean
mtk_aidl_read_int32(
    MtkAidlParcel* parcel,
    gint32* value)
{
    if (mtk_aidl_remaining(parcel) >= sizeof(gint32)) {
        gint32 v;

        /* Copied, the parcel need not be aligned for us */
        memcpy(&v, parcel->data + parcel->pos, sizeof(v));
        parcel->pos += sizeof(v);
        if (value) {
            *value = v;
        }
        return TRUE;
    }
    return FALSE;
}

/* The length of an array, where each element takes at least unit bytes */
static
gboolean
mtk_aidl_read_length(
    MtkAidlParcel* parcel,
    gsize unit,
    gint32* len)
{
    const gsize start = parcel->pos;

    if (mtk_aidl_read_int32(parcel, len)) {
        if (*len == -1 || (*len >= 0 &&
            (gsize)*len <= mtk_aidl_remaining(parcel) / unit)) {
            return TRUE;
        }
        parcel->pos = start;
    }
    return FALSE;
}

gboolean
mtk_aidl_read_string(
    MtkAidlParcel* parcel,
    char** value)
{
    const gsize start = parcel->pos;
    gint32 len;

    *value = NULL;
    /* Characters are two bytes, and the NUL after them is one more */
    if (mtk_aidl_read_length(parcel, 2, &len)) {
        if (len == -1) {
            return TRUE;
        } else {
            const gsize bytes = ((gsize)len + 1) * 2;

            if (bytes <= mtk_aidl_remaining(parcel)) {
                const guint8* chars = parcel->data + parcel->pos;
                gunichar2* units = g_new(gunichar2, len + 1);

                memcpy(units, chars, bytes);
                if (!units[len]) {
                    *value = g_utf16_to_utf8(units, len, NULL, NULL, NULL);
                }
                g_free(units);
                if (*value) {
                    parcel->pos += MIN(ALIGN4(bytes),
                        mtk_aidl_remaining(parcel));
                    return TRUE;
                }
            }
        }
    }
    parcel->pos = start;
    return FALSE;
}

gboolean
mtk_aidl_read_string_array(
    MtkAidlParcel* parcel,
    char*** value)
{
    const gsize start = parcel->pos;
    gint32 count;

    *value = NULL;
    /* Each entry, even a null one, takes four bytes at least */
    if (mtk_aidl_read_length(parcel, 4, &count)) {
        if (count == -1) {
            return TRUE;
        } else {
            char** strv = g_new0(char*, count + 1);
            gint32 i;

            for (i = 0; i < count; i++) {
                if (!mtk_aidl_read_string(parcel, strv + i)) {
                    break;
                }
                if (!strv[i]) {
                    strv[i] = g_strdup("");
                }
            }
            if (i == count) {
                *value = strv;
                return TRUE;
            }
            g_strfreev(strv);
        }
    }
    parcel->pos = start;
    return FALSE;
}

static
gboolean
mtk_aidl_read_array(
    MtkAidlParcel* parcel,
    gsize unit,
    const void** elements,
    guint* count)
{
    gint32 len;

    *elements = NULL;
    *count = 0;
    /* The length is checked against what's left of the parcel */
    if (mtk_aidl_read_length(parcel, unit, &len)) {
        if (len > 0) {
            const gsize bytes = (gsize)len * unit;

            /* A byte[] is padded to four bytes, an int[] needs none */
            *elements = parcel->data + parcel->pos;
            *count = len;
            parcel->pos += MIN(ALIGN4(bytes), mtk_aidl_remaining(parcel));
        }
        return TRUE;
    }
    return FALSE;
}

gboolean
mtk_aidl_read_int32_array(
    MtkAidlParcel* parcel,
    gint32** values,
    guint* count)
{
    const void* elements;

    *values = NULL;
    if (mtk_aidl_read_array(parcel, sizeof(gint32), &elements, count)) {
        if (*count) {
            /* Copied, as the parcel need not be aligned for gint32 */
            *values = g_new(gint32, *count);
            memcpy(*values, elements, *count * sizeof(gint32));
        }
        return TRUE;
    }
    return FALSE;
}

gboolean
mtk_aidl_read_byte_array(
    MtkAidlParcel* parcel,
    const guint8** bytes,
    guint* count)
{
    return mtk_aidl_read_array(parcel, 1, (const void**)bytes, count);
}

gboolean
mtk_aidl_read_parcelable(
    MtkAidlParcel* parcel,
    MtkAidlParcel* content,
    gboolean* non_null)
{
    const gsize start = parcel->pos;
    gint32 present, size;

    mtk_aidl_parcel_init(content, NULL, 0);
    *non_null = FALSE;
    if (mtk_aidl_read_int32(parcel, &present)) {
        if (!present) {
            return TRUE;
        }
        /* The size counts itself */
        if (mtk_aidl_read_int32(parcel, &size) && size >= 4 &&
            (gsize)size - 4 <= mtk_aidl_remaining(parcel)) {
            mtk_aidl_parcel_init(content, parcel->data + parcel->pos,
                size - 4);
            parcel->pos += size - 4;
            *non_null = TRUE;
            return TRUE;
        }
    }
    parcel->pos = start;
    return FALSE;
}

gboolean
mtk_aidl_read_response_info(
    MtkAidlParcel* parcel,
    MtkAidlResponseInfo* info)
{
    const gsize start = parcel->pos;
    MtkAidlParcel content;
    gboolean non_null;

    memset(info, 0, sizeof(*info));
    if (mtk_aidl_read_parcelable(parcel, &content, &non_null) && non_null &&
        mtk_aidl_read_int32(&content, &info->type) &&
        mtk_aidl_read_int32(&content, &info->serial) &&
        mtk_aidl_read_int32(&content, &info->error)) {
        return TRUE;
    }
    memset(info, 0, sizeof(*info));
    parcel->pos = start;
    return FALSE;
}

gboolean
mtk_aidl_read_incoming_call(
    MtkAidlParcel* parcel,
    MtkAidlIncomingCall* call)
{
    const gsize start = parcel->pos;
    MtkAidlParcel content;
    gboolean non_null;

    memset(call, 0, sizeof(*call));
    /* In the order of IncomingCallNotification.writeToParcel */
    if (mtk_aidl_read_parcelable(parcel, &content, &non_null) && non_null &&
        mtk_aidl_read_string(&content, &call->call_id) &&
        mtk_aidl_read_string(&content, &call->number) &&
        mtk_aidl_read_string(&content, &call->type) &&
        mtk_aidl_read_string(&content, &call->call_mode) &&
        mtk_aidl_read_string(&content, &call->seq_no)) {
        /* Neither of these two is needed to answer the call */
        if (mtk_aidl_read_string(&content, &call->redirect_number)) {
            mtk_aidl_read_string(&content, &call->to_number);
        }
        return TRUE;
    }
    mtk_aidl_incoming_call_clear(call);
    parcel->pos = start;
    return FALSE;
}

void
mtk_aidl_incoming_call_clear(
    MtkAidlIncomingCall* call)
{
    g_free(call->call_id);
    g_free(call->number);
    g_free(call->type);
    g_free(call->call_mode);
    g_free(call->seq_no);
    g_free(call->redirect_number);
    g_free(call->to_number);
    memset(call, 0, sizeof(*call));
}

gboolean
mtk_aidl_read_ims_reg_status(
    MtkAidlParcel* parcel,
    MtkAidlImsRegStatus* status)
{
    const gsize start = parcel->pos;
    MtkAidlParcel content;
    gboolean non_null;

    memset(status, 0, sizeof(*status));
    /* In the order of ImsRegStatusInfo.writeToParcel */
    if (mtk_aidl_read_parcelable(parcel, &content, &non_null) && non_null &&
        mtk_aidl_read_int32(&content, &status->report_type)) {
        /* The rest is for the log */
        if (mtk_aidl_read_int32(&content, &status->account_id) &&
            mtk_aidl_read_int32(&content, &status->expire_time) &&
            mtk_aidl_read_int32(&content, &status->error_code) &&
            mtk_aidl_read_string(&content, &status->uri)) {
            mtk_aidl_read_string(&content, &status->error_msg);
        }
        return TRUE;
    }
    mtk_aidl_ims_reg_status_clear(status);
    parcel->pos = start;
    return FALSE;
}

void
mtk_aidl_ims_reg_status_clear(
    MtkAidlImsRegStatus* status)
{
    g_free(status->uri);
    g_free(status->error_msg);
    memset(status, 0, sizeof(*status));
}

gboolean
mtk_aidl_read_send_sms_result(
    MtkAidlParcel* parcel,
    MtkAidlSendSmsResult* result)
{
    const gsize start = parcel->pos;
    MtkAidlParcel content;
    gboolean non_null;
    char* ack_pdu = NULL;

    memset(result, 0, sizeof(*result));
    /* messageRef, ackPDU, errorCode; the ack PDU is of no use to us */
    if (mtk_aidl_read_parcelable(parcel, &content, &non_null) && non_null &&
        mtk_aidl_read_int32(&content, &result->message_ref) &&
        mtk_aidl_read_string(&content, &ack_pdu) &&
        mtk_aidl_read_int32(&content, &result->error_code)) {
        g_free(ack_pdu);
        return TRUE;
    }
    g_free(ack_pdu);
    memset(result, 0, sizeof(*result));
    parcel->pos = start;
    return FALSE;
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
