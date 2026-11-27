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

#include "mtk_aidl.h"

#include <string.h>

/*
 * Parcels written the way android.os.Parcel writes them: int32 in host
 * order, String as its length in UTF-16 units, the units, a NUL unit and
 * padding to four bytes, null as length -1, and a parcelable as a non-null
 * marker, then a size that counts itself, then its fields.
 */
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

        g_assert(units);
        put_int32(buf, len);
        g_byte_array_append(buf, (const guint8*)units, bytes);
        g_byte_array_append(buf, pad, ((bytes + 3) & ~3) - bytes);
        g_free(units);
    } else {
        put_int32(buf, -1);
    }
}

static
guint
begin_parcelable(
    GByteArray* buf)
{
    const guint start = buf->len + 4;

    put_int32(buf, 1);
    put_int32(buf, 0);
    return start;
}

static
void
end_parcelable(
    GByteArray* buf,
    guint start)
{
    const gint32 size = buf->len - start;

    memcpy(buf->data + start, &size, sizeof(size));
}

static
void
init(
    MtkAidlParcel* parcel,
    GByteArray* buf)
{
    mtk_aidl_parcel_init(parcel, buf->data, buf->len);
}

static
void
test_int32(void)
{
    static const guint8 data[] = { 0x2a, 0, 0, 0, 0xff, 0xff, 0xff };
    MtkAidlParcel p;
    gint32 v = 0;

    mtk_aidl_parcel_init(&p, data, sizeof(data));
    g_assert(mtk_aidl_read_int32(&p, &v));
    g_assert_cmpint(v, == ,42);
    /* Three bytes left are not an int32 */
    g_assert(!mtk_aidl_read_int32(&p, &v));
    g_assert_cmpuint(p.pos, == ,4);

    mtk_aidl_parcel_init(&p, NULL, 10);
    g_assert_cmpuint(p.size, == ,0);
    g_assert(!mtk_aidl_read_int32(&p, NULL));
}

static
void
test_string(void)
{
    GByteArray* buf = g_byte_array_new();
    MtkAidlParcel p;
    char* s = NULL;

    put_string(buf, "slot1");
    put_string(buf, "");
    put_string(buf, NULL);
    put_string(buf, "\xc3\xa9\xe2\x82\xac"); /* é€ */
    put_int32(buf, 7);
    init(&p, buf);

    g_assert(mtk_aidl_read_string(&p, &s));
    g_assert_cmpstr(s, == ,"slot1");
    g_free(s);
    /* Five units and a NUL are 12 bytes, so no padding */
    g_assert_cmpuint(p.pos, == ,16);
    g_assert(mtk_aidl_read_string(&p, &s));
    g_assert_cmpstr(s, == ,"");
    g_free(s);
    g_assert(mtk_aidl_read_string(&p, &s));
    g_assert(!s);
    g_assert(mtk_aidl_read_string(&p, &s));
    g_assert_cmpstr(s, == ,"\xc3\xa9\xe2\x82\xac");
    g_free(s);
    g_assert(mtk_aidl_read_int32(&p, NULL));
    g_assert_cmpuint(p.pos, == ,p.size);
    g_byte_array_free(buf, TRUE);
}

static
void
test_string_bad(void)
{
    /* "ab" with 'x' where its NUL should be */
    static const guint8 no_nul[] = { 2, 0, 0, 0, 'a', 0, 'b', 0, 'x', 0 };
    /* Claims 3 units, has room for one */
    static const guint8 too_long[] = { 3, 0, 0, 0, 'a', 0, 0, 0 };
    /*
     * Room for the two units, none for the NUL after them: the parcel ends
     * before the NUL that follows in memory, which must not be read
     */
    static const guint8 no_room[] = { 2, 0, 0, 0, 'a', 0, 'b', 0, 0, 0 };
    static const guint8 negative[] = { 0xfe, 0xff, 0xff, 0xff, 0, 0 };
    static const guint8 huge[] = { 0xff, 0xff, 0xff, 0x7f, 0, 0, 0, 0 };
    /* A lone high surrogate */
    static const guint8 surrogate[] = { 1, 0, 0, 0, 0x00, 0xd8, 0, 0 };
    /* The last string in a transaction, without its two bytes of padding */
    static const guint8 unpadded[] = { 2, 0, 0, 0, 'a', 0, 'b', 0, 0, 0 };
    const guint8* bad[] = { no_nul, too_long, no_room, negative, huge,
        surrogate };
    const gsize sizes[] = { sizeof(no_nul), sizeof(too_long),
        sizeof(no_room) - 2, sizeof(negative), sizeof(huge),
        sizeof(surrogate) };
    MtkAidlParcel p;
    char* s;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(bad); i++) {
        s = (char*)bad; /* anything but NULL */
        mtk_aidl_parcel_init(&p, bad[i], sizes[i]);
        g_assert(!mtk_aidl_read_string(&p, &s));
        g_assert(!s);
        g_assert_cmpuint(p.pos, == ,0);
    }

    mtk_aidl_parcel_init(&p, unpadded, sizeof(unpadded));
    g_assert(mtk_aidl_read_string(&p, &s));
    g_assert_cmpstr(s, == ,"ab");
    g_assert_cmpuint(p.pos, == ,sizeof(unpadded));
    g_free(s);
}

static
void
test_string_array(void)
{
    GByteArray* buf = g_byte_array_new();
    MtkAidlParcel p;
    char** strv = NULL;

    put_int32(buf, 3);
    put_string(buf, "1");
    put_string(buf, NULL);
    put_string(buf, "+31612");
    put_int32(buf, -1);
    init(&p, buf);

    g_assert(mtk_aidl_read_string_array(&p, &strv));
    g_assert_cmpuint(g_strv_length(strv), == ,3);
    g_assert_cmpstr(strv[0], == ,"1");
    g_assert_cmpstr(strv[1], == ,"");
    g_assert_cmpstr(strv[2], == ,"+31612");
    g_strfreev(strv);
    g_assert(mtk_aidl_read_string_array(&p, &strv));
    g_assert(!strv);
    g_assert_cmpuint(p.pos, == ,p.size);
    g_byte_array_free(buf, TRUE);

    /* Says four, has two: nothing is taken */
    buf = g_byte_array_new();
    put_int32(buf, 4);
    put_string(buf, "a");
    put_string(buf, "b");
    put_int32(buf, 0);
    put_int32(buf, 0);
    init(&p, buf);
    g_assert(!mtk_aidl_read_string_array(&p, &strv));
    g_assert(!strv);
    g_assert_cmpuint(p.pos, == ,0);
    g_byte_array_free(buf, TRUE);

    /* More entries than there are bytes for them */
    buf = g_byte_array_new();
    put_int32(buf, 0x10000000);
    put_int32(buf, -1);
    init(&p, buf);
    g_assert(!mtk_aidl_read_string_array(&p, &strv));
    g_assert_cmpuint(p.pos, == ,0);
    g_byte_array_free(buf, TRUE);
}

static
void
test_int32_array(void)
{
    GByteArray* buf = g_byte_array_new();
    MtkAidlParcel p;
    gint32* values = NULL;
    guint count = 9, i;

    /* One byte in front, so the elements aren't aligned for a gint32 */
    g_byte_array_append(buf, (const guint8*)"x", 1);
    put_int32(buf, 7);
    for (i = 0; i < 7; i++) {
        put_int32(buf, i * 10);
    }
    put_int32(buf, -1);
    put_int32(buf, 8);
    put_int32(buf, 1);

    mtk_aidl_parcel_init(&p, buf->data + 1, buf->len - 1);
    g_assert(mtk_aidl_read_int32_array(&p, &values, &count));
    g_assert_cmpuint(count, == ,7);
    for (i = 0; i < 7; i++) {
        g_assert_cmpint(values[i], == ,i * 10);
    }
    g_free(values);
    g_assert(mtk_aidl_read_int32_array(&p, &values, &count));
    g_assert(!values);
    g_assert_cmpuint(count, == ,0);
    /* Eight claimed, one there */
    g_assert(!mtk_aidl_read_int32_array(&p, &values, &count));
    g_assert(!values);
    g_assert_cmpuint(p.pos, == ,p.size - 8);
    g_byte_array_free(buf, TRUE);
}

static
void
test_byte_array(void)
{
    static const guint8 data[] = {
        5, 0, 0, 0, 1, 2, 3, 4, 5, 0xff, 0xff, 0xff,
        0, 0, 0, 0,
        2, 0, 0, 0, 9, 8 /* the last one, unpadded */
    };
    static const guint8 short_data[] = { 5, 0, 0, 0, 1, 2, 3, 4 };
    MtkAidlParcel p;
    const guint8* bytes;
    guint len;

    mtk_aidl_parcel_init(&p, data, sizeof(data));
    g_assert(mtk_aidl_read_byte_array(&p, &bytes, &len));
    g_assert_cmpuint(len, == ,5);
    g_assert(!memcmp(bytes, data + 4, 5));
    g_assert_cmpuint(p.pos, == ,12);
    g_assert(mtk_aidl_read_byte_array(&p, &bytes, &len));
    g_assert_cmpuint(len, == ,0);
    g_assert(!bytes);
    g_assert(mtk_aidl_read_byte_array(&p, &bytes, &len));
    g_assert_cmpuint(len, == ,2);
    g_assert_cmpuint(bytes[1], == ,8);
    g_assert_cmpuint(p.pos, == ,p.size);

    mtk_aidl_parcel_init(&p, short_data, sizeof(short_data));
    g_assert(!mtk_aidl_read_byte_array(&p, &bytes, &len));
    g_assert(!bytes);
    g_assert_cmpuint(p.pos, == ,0);
}

static
void
test_parcelable(void)
{
    GByteArray* buf = g_byte_array_new();
    MtkAidlParcel p, content;
    gboolean non_null = TRUE;
    guint start;
    gint32 v;

    put_int32(buf, 0);              /* a null one */
    start = begin_parcelable(buf);  /* one with a field we don't know */
    put_int32(buf, 1);
    put_int32(buf, 2);
    end_parcelable(buf, start);
    put_int32(buf, 99);
    init(&p, buf);

    g_assert(mtk_aidl_read_parcelable(&p, &content, &non_null));
    g_assert(!non_null);
    g_assert_cmpuint(content.size, == ,0);
    g_assert(mtk_aidl_read_parcelable(&p, &content, &non_null));
    g_assert(non_null);
    g_assert_cmpuint(content.size, == ,8);
    g_assert(mtk_aidl_read_int32(&content, &v));
    g_assert_cmpint(v, == ,1);
    /* Whatever is left of it, what follows is next */
    g_assert(mtk_aidl_read_int32(&p, &v));
    g_assert_cmpint(v, == ,99);
    g_byte_array_free(buf, TRUE);
}

static
void
test_parcelable_bad(void)
{
    static const guint8 small[] = { 1, 0, 0, 0, 3, 0, 0, 0 };
    static const guint8 beyond[] = { 1, 0, 0, 0, 12, 0, 0, 0, 0, 0, 0, 0 };
    static const guint8 cut[] = { 1, 0, 0, 0, 8 };
    const guint8* bad[] = { small, beyond, cut };
    const gsize sizes[] = { sizeof(small), sizeof(beyond), sizeof(cut) };
    MtkAidlParcel p, content;
    gboolean non_null;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(bad); i++) {
        non_null = TRUE;
        mtk_aidl_parcel_init(&p, bad[i], sizes[i]);
        g_assert(!mtk_aidl_read_parcelable(&p, &content, &non_null));
        g_assert(!non_null);
        g_assert_cmpuint(content.size, == ,0);
        g_assert_cmpuint(p.pos, == ,0);
    }
}

static
void
test_response_info(void)
{
    /* As a Brax3 sent it: non-null, size 16, type 0, serial 0x122, error 0 */
    static const guint8 data[] = {
        1, 0, 0, 0, 0x10, 0, 0, 0, 0, 0, 0, 0,
        0x22, 0x01, 0, 0, 0, 0, 0, 0
    };
    static const guint8 short_info[] = {
        1, 0, 0, 0, 0x0c, 0, 0, 0, 0, 0, 0, 0, 0x22, 0x01, 0, 0
    };
    static const guint8 null_info[] = { 0, 0, 0, 0 };
    MtkAidlParcel p;
    MtkAidlResponseInfo info;

    mtk_aidl_parcel_init(&p, data, sizeof(data));
    g_assert(mtk_aidl_read_response_info(&p, &info));
    g_assert_cmpint(info.type, == ,0);
    g_assert_cmpint(info.serial, == ,0x122);
    g_assert_cmpint(info.error, == ,0);

    /* No error field */
    mtk_aidl_parcel_init(&p, short_info, sizeof(short_info));
    g_assert(!mtk_aidl_read_response_info(&p, &info));
    g_assert_cmpint(info.serial, == ,0);
    g_assert_cmpuint(p.pos, == ,0);

    mtk_aidl_parcel_init(&p, null_info, sizeof(null_info));
    g_assert(!mtk_aidl_read_response_info(&p, &info));
    g_assert_cmpuint(p.pos, == ,0);
}

static
void
test_incoming_call(void)
{
    GByteArray* buf = g_byte_array_new();
    MtkAidlParcel p;
    MtkAidlIncomingCall call;
    guint start;

    start = begin_parcelable(buf);
    put_string(buf, "1");
    put_string(buf, "+31612");
    put_string(buf, "0");
    put_string(buf, "20");
    put_string(buf, "3");
    put_string(buf, NULL);
    put_string(buf, "+31687");
    end_parcelable(buf, start);
    /* An older one, without the last two */
    start = begin_parcelable(buf);
    put_string(buf, "2");
    put_string(buf, "+31613");
    put_string(buf, "0");
    put_string(buf, "20");
    put_string(buf, "4");
    end_parcelable(buf, start);
    /* One without seqNo, which answering needs */
    start = begin_parcelable(buf);
    put_string(buf, "3");
    put_string(buf, "+31614");
    put_string(buf, "0");
    put_string(buf, "20");
    end_parcelable(buf, start);
    init(&p, buf);

    g_assert(mtk_aidl_read_incoming_call(&p, &call));
    g_assert_cmpstr(call.call_id, == ,"1");
    g_assert_cmpstr(call.number, == ,"+31612");
    g_assert_cmpstr(call.call_mode, == ,"20");
    g_assert_cmpstr(call.seq_no, == ,"3");
    g_assert(!call.redirect_number);
    g_assert_cmpstr(call.to_number, == ,"+31687");
    mtk_aidl_incoming_call_clear(&call);
    g_assert(!call.call_id);

    g_assert(mtk_aidl_read_incoming_call(&p, &call));
    g_assert_cmpstr(call.call_id, == ,"2");
    g_assert_cmpstr(call.seq_no, == ,"4");
    g_assert(!call.to_number);
    mtk_aidl_incoming_call_clear(&call);

    start = p.pos;
    g_assert(!mtk_aidl_read_incoming_call(&p, &call));
    g_assert(!call.call_id);
    g_assert(!call.number);
    g_assert_cmpuint(p.pos, == ,start);
    g_byte_array_free(buf, TRUE);
}

static
void
test_ims_reg_status(void)
{
    GByteArray* buf = g_byte_array_new();
    MtkAidlParcel p;
    MtkAidlImsRegStatus status;
    guint start;

    start = begin_parcelable(buf);
    put_int32(buf, 1);   /* IMS_REGISTERED */
    put_int32(buf, 8);
    put_int32(buf, 3600);
    put_int32(buf, 0);
    put_string(buf, "sip:+31612@ims");
    put_string(buf, NULL);
    end_parcelable(buf, start);
    start = begin_parcelable(buf);
    put_int32(buf, 2);   /* the report type alone is enough */
    end_parcelable(buf, start);
    put_int32(buf, 0);   /* null */
    init(&p, buf);

    g_assert(mtk_aidl_read_ims_reg_status(&p, &status));
    g_assert_cmpint(status.report_type, == ,1);
    g_assert_cmpint(status.expire_time, == ,3600);
    g_assert_cmpstr(status.uri, == ,"sip:+31612@ims");
    g_assert(!status.error_msg);
    mtk_aidl_ims_reg_status_clear(&status);
    g_assert(!status.uri);

    g_assert(mtk_aidl_read_ims_reg_status(&p, &status));
    g_assert_cmpint(status.report_type, == ,2);
    g_assert(!status.uri);
    mtk_aidl_ims_reg_status_clear(&status);

    start = p.pos;
    g_assert(!mtk_aidl_read_ims_reg_status(&p, &status));
    g_assert_cmpuint(p.pos, == ,start);
    g_byte_array_free(buf, TRUE);
}

int
main(
    int argc,
    char* argv[])
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/aidl/int32", test_int32);
    g_test_add_func("/aidl/string", test_string);
    g_test_add_func("/aidl/string_bad", test_string_bad);
    g_test_add_func("/aidl/string_array", test_string_array);
    g_test_add_func("/aidl/int32_array", test_int32_array);
    g_test_add_func("/aidl/byte_array", test_byte_array);
    g_test_add_func("/aidl/parcelable", test_parcelable);
    g_test_add_func("/aidl/parcelable_bad", test_parcelable_bad);
    g_test_add_func("/aidl/response_info", test_response_info);
    g_test_add_func("/aidl/incoming_call", test_incoming_call);
    g_test_add_func("/aidl/ims_reg_status", test_ims_reg_status);
    return g_test_run();
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
