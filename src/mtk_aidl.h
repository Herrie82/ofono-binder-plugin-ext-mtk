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

#ifndef MTK_AIDL_H
#define MTK_AIDL_H

#include <glib.h>

/*
 * Reads what an AIDL (stable, /dev/binder) MediaTek RIL sends: int32,
 * String (UTF-16), String[], int[], byte[] and parcelables, in the layout
 * android.os.Parcel writes them. Everything is checked against the size of
 * the transaction; a read that would run past it fails and leaves the
 * parcel where it was.
 */
typedef struct mtk_aidl_parcel {
    const guint8* data;
    gsize size;
    gsize pos;
} MtkAidlParcel;

void
mtk_aidl_parcel_init(
    MtkAidlParcel* parcel,
    const void* data,
    gsize size)
    G_GNUC_INTERNAL;

gboolean
mtk_aidl_read_int32(
    MtkAidlParcel* parcel,
    gint32* value)
    G_GNUC_INTERNAL;

/* A null String reads as NULL with TRUE; the caller frees the result */
gboolean
mtk_aidl_read_string(
    MtkAidlParcel* parcel,
    char** value)
    G_GNUC_INTERNAL;

/* A null String[] reads as NULL with TRUE, null entries as "" */
gboolean
mtk_aidl_read_string_array(
    MtkAidlParcel* parcel,
    char*** value)
    G_GNUC_INTERNAL;

/* A copy, which the caller frees; a null array reads as NULL, count 0 */
gboolean
mtk_aidl_read_int32_array(
    MtkAidlParcel* parcel,
    gint32** values,
    guint* count)
    G_GNUC_INTERNAL;

/* Points into the parcel; a null array reads as NULL with count 0 */
gboolean
mtk_aidl_read_byte_array(
    MtkAidlParcel* parcel,
    const guint8** bytes,
    guint* count)
    G_GNUC_INTERNAL;

/*
 * The fields of a parcelable written with writeTypedObject: content covers
 * them alone, and the parcel moves past the whole parcelable. A sender may
 * have fewer fields (an older version) or more (a newer one): the reads in
 * content just fail at its end, and what follows is not affected.
 */
gboolean
mtk_aidl_read_parcelable(
    MtkAidlParcel* parcel,
    MtkAidlParcel* content,
    gboolean* non_null)
    G_GNUC_INTERNAL;

/* android.hardware.radio.RadioResponseInfo */
typedef struct mtk_aidl_response_info {
    gint32 type;
    gint32 serial;
    gint32 error;
} MtkAidlResponseInfo;

gboolean
mtk_aidl_read_response_info(
    MtkAidlParcel* parcel,
    MtkAidlResponseInfo* info)
    G_GNUC_INTERNAL;

/* vendor.mediatek.hardware.mtkradioex.voice.IncomingCallNotification */
typedef struct mtk_aidl_incoming_call {
    char* call_id;
    char* number;
    char* type;
    char* call_mode;
    char* seq_no;
    char* redirect_number;
    char* to_number;
} MtkAidlIncomingCall;

gboolean
mtk_aidl_read_incoming_call(
    MtkAidlParcel* parcel,
    MtkAidlIncomingCall* call)
    G_GNUC_INTERNAL;

void
mtk_aidl_incoming_call_clear(
    MtkAidlIncomingCall* call)
    G_GNUC_INTERNAL;

/* vendor.mediatek.hardware.mtkradioex.ims.ImsRegStatusInfo */
typedef struct mtk_aidl_ims_reg_status {
    gint32 report_type;
    gint32 account_id;
    gint32 expire_time;
    gint32 error_code;
    char* uri;
    char* error_msg;
} MtkAidlImsRegStatus;

gboolean
mtk_aidl_read_ims_reg_status(
    MtkAidlParcel* parcel,
    MtkAidlImsRegStatus* status)
    G_GNUC_INTERNAL;

void
mtk_aidl_ims_reg_status_clear(
    MtkAidlImsRegStatus* status)
    G_GNUC_INTERNAL;

/* android.hardware.radio.messaging.SendSmsResult */
typedef struct mtk_aidl_send_sms_result {
    gint32 message_ref;
    gint32 error_code;
} MtkAidlSendSmsResult;

gboolean
mtk_aidl_read_send_sms_result(
    MtkAidlParcel* parcel,
    MtkAidlSendSmsResult* result)
    G_GNUC_INTERNAL;

#endif /* MTK_AIDL_H */

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
