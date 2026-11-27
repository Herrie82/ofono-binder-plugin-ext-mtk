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

#include "fake_gbinder.h"
#include "binder_util.h"
#include "dbus_ext.h"

#include <ofono/log.h>

#include <gbinder.h>

#include <string.h>

const char* const* fake_services;
int fake_sync_status;
gboolean fake_fail_transact;
GPtrArray* fake_txs;
FakeAtDispatch fake_at_dispatch;
void* fake_at_radio;
guint32 fake_atci_serial;
gboolean fake_atci_ok;
char* fake_atci_text;

static int fake_sm;
static GSList* fake_locals;
static gulong fake_last_id;

typedef struct fake_client {
    char* iface;
} FakeClient;

typedef struct fake_request {
    FakeClient* client;
    GString* args;
    GSList* allocs;
} FakeRequest;

typedef struct fake_local {
    char* iface;
    GBinderLocalTransactFunc handler;
    void* user_data;
} FakeLocal;

typedef struct fake_remote_request {
    const char* iface;
    const guint8* data;
    gsize size;
} FakeRemoteRequest;

/* GBinderReader and GBinderWriter are opaque, a few pointers wide */
typedef struct fake_reader {
    const FakeRemoteRequest* req;
    gsize pos;
} FakeReader;
G_STATIC_ASSERT(sizeof(FakeReader) <= sizeof(GBinderReader));

typedef struct fake_writer {
    FakeRequest* req;
} FakeWriter;
G_STATIC_ASSERT(sizeof(FakeWriter) <= sizeof(GBinderWriter));

static
void
fake_tx_free(
    gpointer data)
{
    FakeTx* tx = data;

    g_free(tx->iface);
    g_free(tx->args);
    g_free(tx);
}

void
fake_gbinder_reset(void)
{
    if (fake_txs) {
        g_ptr_array_free(fake_txs, TRUE);
    }
    fake_txs = g_ptr_array_new_with_free_func(fake_tx_free);
    fake_services = NULL;
    fake_sync_status = 0;
    fake_fail_transact = FALSE;
    fake_at_dispatch = NULL;
    fake_at_radio = NULL;
    fake_atci_serial = 0;
    fake_atci_ok = FALSE;
    g_free(fake_atci_text);
    fake_atci_text = NULL;
}

const FakeTx*
fake_last_tx(void)
{
    g_assert(fake_txs && fake_txs->len);
    return g_ptr_array_index(fake_txs, fake_txs->len - 1);
}

gint32
fake_tx_serial(
    const FakeTx* tx)
{
    g_assert(tx->args[0] == 'i');
    return (gint32)g_ascii_strtoll(tx->args + 1, NULL, 10);
}

guint
fake_local_objects(void)
{
    return g_slist_length(fake_locals);
}

int
fake_deliver(
    const char* iface,
    guint code,
    const void* data,
    gsize len)
{
    GSList* l;

    for (l = fake_locals; l; l = l->next) {
        FakeLocal* local = l->data;

        if (!strcmp(local->iface, iface)) {
            FakeRemoteRequest req = { local->iface, data, len };
            int status = GBINDER_STATUS_OK;
            GBinderLocalReply* reply = local->handler((GBinderLocalObject*)
                local, (GBinderRemoteRequest*)&req, code, 0, &status,
                local->user_data);

            g_assert(!reply);
            return status;
        }
    }
    g_assert_not_reached();
    return GBINDER_STATUS_FAILED;
}

static
FakeTx*
fake_record(
    GBinderClient* client,
    guint32 code,
    GBinderLocalRequest* req,
    gboolean oneway)
{
    FakeTx* tx = g_new0(FakeTx, 1);
    FakeRequest* r = (FakeRequest*)req;

    tx->iface = g_strdup(((FakeClient*)client)->iface);
    tx->code = code;
    tx->args = g_strdup(r ? g_strstrip(r->args->str) : "");
    tx->oneway = oneway;
    tx->id = ++fake_last_id;
    g_ptr_array_add(fake_txs, tx);
    return tx;
}

/*==========================================================================*
 * Service manager, clients and local objects
 *==========================================================================*/

GBinderServiceManager*
gbinder_servicemanager_new(
    const char* dev)
{
    return (GBinderServiceManager*)&fake_sm;
}

void
gbinder_servicemanager_unref(
    GBinderServiceManager* sm)
{
}

GBinderRemoteObject*
gbinder_servicemanager_get_service_sync(
    GBinderServiceManager* sm,
    const char* name,
    int* status)
{
    const char* const* s;

    for (s = fake_services; s && *s; s++) {
        if (!strcmp(*s, name)) {
            /* Any pointer will do, nothing looks into it */
            return (GBinderRemoteObject*)*s;
        }
    }
    return NULL;
}

GBinderLocalObject*
gbinder_servicemanager_new_local_object(
    GBinderServiceManager* sm,
    const char* iface,
    GBinderLocalTransactFunc handler,
    void* user_data)
{
    FakeLocal* local = g_new0(FakeLocal, 1);

    local->iface = g_strdup(iface);
    local->handler = handler;
    local->user_data = user_data;
    fake_locals = g_slist_append(fake_locals, local);
    return (GBinderLocalObject*)local;
}

void
gbinder_local_object_set_stability(
    GBinderLocalObject* obj,
    GBINDER_STABILITY_LEVEL stability)
{
    g_assert(obj);
    g_assert_cmpint(stability, == ,GBINDER_STABILITY_VINTF);
}

void
gbinder_local_object_drop(
    GBinderLocalObject* obj)
{
    if (obj) {
        FakeLocal* local = (FakeLocal*)obj;

        fake_locals = g_slist_remove(fake_locals, local);
        g_free(local->iface);
        g_free(local);
    }
}

GBinderClient*
gbinder_client_new(
    GBinderRemoteObject* object,
    const char* iface)
{
    FakeClient* client = g_new0(FakeClient, 1);

    g_assert(object);
    client->iface = g_strdup(iface);
    return (GBinderClient*)client;
}

void
gbinder_client_unref(
    GBinderClient* client)
{
    if (client) {
        FakeClient* c = (FakeClient*)client;

        g_free(c->iface);
        g_free(c);
    }
}

GBinderLocalRequest*
gbinder_client_new_request2(
    GBinderClient* client,
    guint32 code)
{
    FakeRequest* req = g_new0(FakeRequest, 1);

    g_assert(client);
    req->client = (FakeClient*)client;
    req->args = g_string_new(NULL);
    return (GBinderLocalRequest*)req;
}

void
gbinder_local_request_unref(
    GBinderLocalRequest* req)
{
    if (req) {
        FakeRequest* r = (FakeRequest*)req;

        g_string_free(r->args, TRUE);
        g_slist_free_full(r->allocs, g_free);
        g_free(r);
    }
}

void
gbinder_local_request_init_writer(
    GBinderLocalRequest* req,
    GBinderWriter* writer)
{
    memset(writer, 0, sizeof(*writer));
    ((FakeWriter*)writer)->req = (FakeRequest*)req;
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
    if (fake_fail_transact) {
        return 0;
    }
    return fake_record(client, code, req, TRUE)->id;
}

GBinderRemoteReply*
gbinder_client_transact_sync_reply(
    GBinderClient* client,
    guint32 code,
    GBinderLocalRequest* req,
    int* status)
{
    fake_record(client, code, req, FALSE);
    if (status) {
        *status = fake_sync_status;
    }
    return NULL;
}

int
gbinder_client_transact_sync_oneway(
    GBinderClient* client,
    guint32 code,
    GBinderLocalRequest* req)
{
    fake_record(client, code, req, TRUE);
    return 0;
}

void
gbinder_client_cancel(
    GBinderClient* client,
    gulong id)
{
    guint i;

    for (i = 0; id && i < fake_txs->len; i++) {
        FakeTx* tx = g_ptr_array_index(fake_txs, i);

        if (tx->id == id) {
            tx->cancelled = TRUE;
        }
    }
}

void
gbinder_remote_reply_unref(
    GBinderRemoteReply* reply)
{
    g_assert(!reply);
}

void
gbinder_buffer_free(
    GBinderBuffer* buf)
{
}

/*==========================================================================*
 * Writer
 *==========================================================================*/

static
GString*
fake_args(
    GBinderWriter* writer)
{
    return ((FakeWriter*)writer)->req->args;
}

void
gbinder_writer_append_int32(
    GBinderWriter* writer,
    guint32 value)
{
    g_string_append_printf(fake_args(writer), "i%d ", (gint32)value);
}

void
gbinder_writer_append_bool(
    GBinderWriter* writer,
    gboolean value)
{
    g_string_append_printf(fake_args(writer), "b%d ", value ? 1 : 0);
}

void
gbinder_writer_append_string16(
    GBinderWriter* writer,
    const char* utf8)
{
    if (utf8) {
        g_string_append_printf(fake_args(writer), "s'%s' ", utf8);
    } else {
        g_string_append(fake_args(writer), "s- ");
    }
}

void
gbinder_writer_append_byte_array(
    GBinderWriter* writer,
    const void* bytes,
    gint32 len)
{
    GString* args = fake_args(writer);
    gint32 i;

    g_string_append_c(args, 'y');
    for (i = 0; i < len; i++) {
        g_string_append_printf(args, "%02x", ((const guint8*)bytes)[i]);
    }
    g_string_append_c(args, ' ');
}

void
gbinder_writer_append_local_object(
    GBinderWriter* writer,
    GBinderLocalObject* obj)
{
    g_string_append_printf(fake_args(writer), "o<%s> ",
        obj ? ((FakeLocal*)obj)->iface : "null");
}

void
gbinder_writer_start_parcelable(
    GBinderWriter* writer,
    GBinderWriter* parcelable)
{
    *parcelable = *writer;
    g_string_append(fake_args(writer), "{ ");
}

void
gbinder_writer_finish_parcelable(
    GBinderWriter* parcelable)
{
    g_string_append(fake_args(parcelable), "} ");
}

/* HIDL writes, which these tests don't look at */

void*
gbinder_writer_malloc(
    GBinderWriter* writer,
    gsize size)
{
    FakeRequest* req = ((FakeWriter*)writer)->req;
    void* ptr = g_malloc0(size);

    req->allocs = g_slist_prepend(req->allocs, ptr);
    return ptr;
}

void*
gbinder_writer_malloc0(
    GBinderWriter* writer,
    gsize size)
{
    return gbinder_writer_malloc(writer, size);
}

guint
gbinder_writer_append_buffer_object(
    GBinderWriter* writer,
    const void* buf,
    gsize len)
{
    g_string_append(fake_args(writer), "h ");
    return 0;
}

guint
gbinder_writer_append_buffer_object_with_parent(
    GBinderWriter* writer,
    const void* buf,
    gsize len,
    const GBinderParent* parent)
{
    g_string_append(fake_args(writer), "h ");
    return 0;
}

char*
gbinder_writer_strdup(
    GBinderWriter* writer,
    const char* str)
{
    char* copy = NULL;

    if (str) {
        copy = gbinder_writer_malloc(writer, strlen(str) + 1);
        strcpy(copy, str);
    }
    return copy;
}

/*
 * A HIDL string goes out after the call has returned, and only points at
 * its text: that must belong to the request, like what it wrote itself.
 */
static
void
fake_assert_owned(
    GBinderWriter* writer,
    const char* str)
{
    g_assert(!str || g_slist_find(((FakeWriter*)writer)->req->allocs, str));
}

void
gbinder_writer_append_hidl_string(
    GBinderWriter* writer,
    const char* str)
{
    fake_assert_owned(writer, str);
    if (str) {
        g_string_append_printf(fake_args(writer), "h'%s' ", str);
    } else {
        g_string_append(fake_args(writer), "h- ");
    }
}

void
gbinder_writer_append_hidl_string_vec(
    GBinderWriter* writer,
    const char* data[],
    gssize count)
{
    GString* args = fake_args(writer);
    gssize i;

    g_assert(count >= 0);
    g_string_append(args, "v[");
    for (i = 0; i < count; i++) {
        fake_assert_owned(writer, data[i]);
        g_string_append_printf(args, i ? ",'%s'" : "'%s'", data[i]);
    }
    g_string_append(args, "] ");
}

void
gbinder_writer_append_hidl_vec(
    GBinderWriter* writer,
    const void* base,
    guint count,
    guint elemsize)
{
    g_string_append(fake_args(writer), "h ");
}

const void*
gbinder_writer_get_data(
    GBinderWriter* writer,
    gsize* size)
{
    if (size) {
        *size = 0;
    }
    return NULL;
}

void
binder_copy_hidl_string(
    GBinderWriter* writer,
    GBinderHidlString* dest,
    const char* src)
{
}

void
binder_append_hidl_string_with_parent(
    GBinderWriter* writer,
    const GBinderHidlString* str,
    guint32 index,
    guint32 offset)
{
}

/*==========================================================================*
 * Remote requests and their readers
 *==========================================================================*/

const char*
gbinder_remote_request_interface(
    GBinderRemoteRequest* req)
{
    return ((FakeRemoteRequest*)req)->iface;
}

void
gbinder_remote_request_init_reader(
    GBinderRemoteRequest* req,
    GBinderReader* reader)
{
    FakeReader* r = (FakeReader*)reader;

    memset(reader, 0, sizeof(*reader));
    r->req = (FakeRemoteRequest*)req;
}

const void*
gbinder_reader_get_data(
    const GBinderReader* reader,
    gsize* size)
{
    const FakeReader* r = (const FakeReader*)reader;

    if (size) {
        *size = r->req ? r->req->size : 0;
    }
    return r->req ? r->req->data : NULL;
}

gsize
gbinder_reader_bytes_remaining(
    const GBinderReader* reader)
{
    const FakeReader* r = (const FakeReader*)reader;

    return r->req ? r->req->size - r->pos : 0;
}

void
gbinder_reader_copy(
    GBinderReader* dest,
    const GBinderReader* src)
{
    *dest = *src;
}

/*
 * HIDL reads, in a layout of the tests' own: ints as they are, a vector
 * as its length followed by NUL-terminated strings or by ints. A struct
 * reads as nothing.
 */

static
gboolean
fake_read_int(
    GBinderReader* reader,
    gint32* value)
{
    FakeReader* r = (FakeReader*)reader;

    if (r->req && r->req->size - r->pos >= sizeof(*value)) {
        memcpy(value, r->req->data + r->pos, sizeof(*value));
        r->pos += sizeof(*value);
        return TRUE;
    }
    return FALSE;
}

const void*
gbinder_reader_read_hidl_struct1(
    GBinderReader* reader,
    gsize size)
{
    return NULL;
}

GBinderBuffer*
gbinder_reader_read_buffer(
    GBinderReader* reader)
{
    return NULL;
}

const char*
gbinder_reader_read_hidl_string_c(
    GBinderReader* reader)
{
    return NULL;
}

char**
gbinder_reader_read_hidl_string_vec(
    GBinderReader* reader)
{
    FakeReader* r = (FakeReader*)reader;
    gint32 count, i;
    char** strv;

    if (!fake_read_int(reader, &count) || count < 0) {
        return NULL;
    }
    strv = g_new0(char*, count + 1);
    for (i = 0; i < count; i++) {
        const char* str = (const char*)r->req->data + r->pos;
        const char* nul = memchr(str, 0, r->req->size - r->pos);

        g_assert(nul);
        strv[i] = g_strdup(str);
        r->pos += nul - str + 1;
    }
    return strv;
}

const void*
gbinder_reader_read_hidl_vec(
    GBinderReader* reader,
    gsize* count,
    gsize* elemsize)
{
    return NULL;
}

const void*
gbinder_reader_read_hidl_vec1(
    GBinderReader* reader,
    gsize* count,
    guint expected_elemsize)
{
    FakeReader* r = (FakeReader*)reader;
    gint32 n;
    const void* values;

    g_assert_cmpuint(expected_elemsize, == ,sizeof(gint32));
    if (!fake_read_int(reader, &n) || n < 0 ||
        (gsize)n * sizeof(gint32) > r->req->size - r->pos) {
        return NULL;
    }
    values = r->req->data + r->pos;
    r->pos += n * sizeof(gint32);
    if (count) {
        *count = n;
    }
    return values;
}

gboolean
gbinder_reader_read_int32(
    GBinderReader* reader,
    gint32* value)
{
    return fake_read_int(reader, value);
}

gboolean
gbinder_reader_read_uint32(
    GBinderReader* reader,
    guint32* value)
{
    return fake_read_int(reader, (gint32*)value);
}

/*==========================================================================*
 * dbus_ext and ofono
 *==========================================================================*/

DBusExt*
dbus_ext_new(
    MtkRadioExt* radio,
    const char* slot,
    AtCommandDispatchFunc dispatch)
{
    fake_at_dispatch = (FakeAtDispatch)dispatch;
    fake_at_radio = radio;
    return (DBusExt*)g_strdup(slot);
}

void
dbus_ext_free(
    DBusExt* self)
{
    g_free(self);
}

gboolean
dbus_ext_handle_atci_response(
    DBusExt* self,
    guint32 serial,
    gboolean ok,
    const void* response,
    gsize len)
{
    fake_atci_serial = serial;
    fake_atci_ok = ok;
    g_free(fake_atci_text);
    fake_atci_text = g_strndup(response, len);
    return TRUE;
}

void
ofono_debug(
    const char* format,
    ...)
{
}

void
ofono_warn(
    const char* format,
    ...)
{
}

void
ofono_encode_hex(
    const void* in,
    unsigned int n,
    char* out)
{
    static const char digits[] = "0123456789ABCDEF";
    const guint8* bytes = in;
    unsigned int i;

    for (i = 0; i < n; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 0xf];
    }
    out[2 * n] = 0;
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
