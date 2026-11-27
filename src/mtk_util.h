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

#ifndef MTK_UTIL_H
#define MTK_UTIL_H

#include <glib.h>

/* Decoded callInfoIndication (+ECPI). number points into the input. */
typedef struct mtk_util_call_info {
    guint call_id;
    guint msg_type;
    guint call_mode;
    const char* number;
} MtkUtilCallInfo;

gboolean
mtk_util_parse_call_info(
    char* const* data,
    MtkUtilCallInfo* info)
    G_GNUC_INTERNAL;

/* Modem path for "imsSlotN", NULL if slot isn't one. Free with g_free. */
char*
mtk_util_modem_path(
    const char* slot)
    G_GNUC_INTERNAL;

/* Modem output as valid UTF-8, up to the first NUL. Free with g_free. */
char*
mtk_util_at_response_text(
    const void* data,
    gsize len)
    G_GNUC_INTERNAL;

/*
 * TP-MR of an SMS-STATUS-REPORT PDU that starts with the SMSC address.
 * FALSE if pdu isn't a complete status report.
 */
gboolean
mtk_util_status_report_ref(
    const guint8* pdu,
    gsize len,
    guint* msg_ref)
    G_GNUC_INTERNAL;

/*
 * Comma separated IPv4 addresses from an "au" variant (NetworkManager) or
 * an "as" one (ConnMan, whose IPv6 servers are left out). Free with g_free.
 */
char*
mtk_util_dns_servers(
    GVariant* nameservers,
    guint32* count)
    G_GNUC_INTERNAL;

/*
 * The country a mobile country code is in, as ISO 3166 alpha-2 in upper
 * case, from the mobile-broadband-provider-info database (which lists the
 * networks of each country). NULL if it's not in there. Free with g_free.
 */
char*
mtk_util_country_for_mcc(
    const char* database,
    const char* mcc)
    G_GNUC_INTERNAL;

/*
 * The Wi-Fi calling preference by its name in the slot's configuration:
 * "wifi", "cellular" or "wifi-only". WFC_PREFERENCE_NONE for anything else.
 */
guint
mtk_util_wfc_preference(
    const char* name)
    G_GNUC_INTERNAL;

/* The prefix length of a dotted IPv4 netmask, 0 if it is not one */
guint32
mtk_util_ipv4_prefix_len(
    const char* netmask)
    G_GNUC_INTERNAL;

/*
 * The numbers 3GPP TS 22.101 (10.1.1) has a phone treat as emergency ones
 * whatever the SIM and the network say: 112 and 911 always, the rest when
 * there is no SIM. A phone that can't tell otherwise takes all of them.
 */
gboolean
mtk_util_is_emergency_number(
    const char* number)
    G_GNUC_INTERNAL;

#endif /* MTK_UTIL_H */

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
