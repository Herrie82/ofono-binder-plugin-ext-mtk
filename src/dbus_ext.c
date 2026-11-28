/*
 *  oFono - Open Source Telephony - binder based adaptation MTK plugin
 *
 *  Copyright (C) 2025 Furi Labs
 *  Copyright (C) 2025 Jesus Higueras <jesus@furilabs.com>
 *  Copyright (C) 2025 Bardia Moshiri <bardia@furilabs.com>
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

#include <ofono/log.h>
#include <ofono/dbus.h>
#include <ofono/gdbus.h>
#include <ofono/modem.h>
#include <ofono/watch.h>

#include "dbus_ext.h"
#include "mtk_radio_ext.h"
#include "mtk_util.h"

#include <string.h>

#define AT_COMMAND_INTERFACE OFONO_SERVICE ".mtk.AtCommand"
/*
 * The name this interface had in FuriLabs' tree, which their ofono2mm
 * and other tools still call. Kept as an alias of the same methods, so
 * those keep working with this one; new users take the name above.
 */
#define AT_COMMAND_INTERFACE_COMPAT OFONO_SERVICE ".FuriLabs.AT"
#define IMS_INTERFACE OFONO_SERVICE ".mtk.IpMultimediaSystem"
#define IMS_BEARER "Bearer"
#define IMS_WFC_PREFERENCE "WfcPreference"

#define AT_COMMAND_MAX_LEN (1024)
#define AT_COMMAND_MAX_PENDING (16)
#define AT_COMMAND_TIMEOUT_SEC (30)

struct dbus_ext {
    MtkRadioExt* radio;
    struct ofono_watch* watch;
    struct ofono_modem* modem; /* the one that has our interface */
    gulong modem_watch_id;
    const char* bearer; /* "wifi", "cellular" or "" */
    int reg_state; /* the last imsRegistrationInfo */
    int capability;
    int eireg_wifi; /* the last +EIREG, call RAT or Wi-Fi PDN report:
                     * 1, 0, or -1 before the first */
    const char* wfc_preference; /* as sent to the modem, "" before that */
    GHashTable* requests; /* serial => DBusExtRequest */
    guint32 last_serial;
    AtCommandDispatchFunc dispatch;
    char* path;
};

typedef struct dbus_ext_request {
    DBusExt* ext;
    guint32 serial;
    guint timeout_id;
    DBusMessage* msg;
} DBusExtRequest;

#define KEY(serial) GUINT_TO_POINTER(serial)

static
void
dbus_ext_request_free(
    gpointer data)
{
    DBusExtRequest* req = data;

    if (req->timeout_id) {
        g_source_remove(req->timeout_id);
    }
    dbus_message_unref(req->msg);
    g_free(req);
}

/* Replies with an error and forgets the request */
static
void
dbus_ext_request_fail(
    DBusExtRequest* req,
    const char* text)
{
    DBusExt* self = req->ext;

    g_dbus_send_message(ofono_dbus_get_connection(),
        dbus_message_new_error(req->msg, DBUS_ERROR_FAILED, text));
    g_hash_table_remove(self->requests, KEY(req->serial));
}

static
gboolean
dbus_ext_request_timeout(
    gpointer user_data)
{
    DBusExtRequest* req = user_data;

    req->timeout_id = 0;
    dbus_ext_request_fail(req, "AT command timed out");
    return G_SOURCE_REMOVE;
}

/* The AT channel gives full control over the modem: root only */
static
gboolean
dbus_ext_sender_allowed(
    DBusConnection* conn,
    DBusMessage* msg)
{
    const char* sender = dbus_message_get_sender(msg);
    gboolean allowed = FALSE;

    if (sender) {
        DBusError error;
        unsigned long uid;

        dbus_error_init(&error);
        uid = dbus_bus_get_unix_user(conn, sender, &error);
        if (dbus_error_is_set(&error)) {
            DBG("Can't identify %s: %s", sender, error.message);
            dbus_error_free(&error);
        } else {
            allowed = (uid == 0);
        }
    }
    return allowed;
}

static
DBusMessage*
dbus_ext_at_command_send(
    DBusConnection* conn,
    DBusMessage* msg,
    void* data)
{
    DBusExt* self = data;
    DBusExtRequest* req;
    const char* command;

    if (!dbus_ext_sender_allowed(conn, msg)) {
        return dbus_message_new_error(msg, DBUS_ERROR_ACCESS_DENIED,
            "AT commands are restricted to root");
    }

    if (!dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &command,
        DBUS_TYPE_INVALID) || !command[0] ||
        strlen(command) > AT_COMMAND_MAX_LEN) {
        return dbus_message_new_error(msg, DBUS_ERROR_INVALID_ARGS,
            "Invalid AT command");
    }

    if (g_hash_table_size(self->requests) >= AT_COMMAND_MAX_PENDING) {
        return dbus_message_new_error(msg, DBUS_ERROR_LIMITS_EXCEEDED,
            "Too many pending AT commands");
    }

    req = g_new0(DBusExtRequest, 1);
    req->ext = self;
    do {
        req->serial = ++self->last_serial;
    } while (!req->serial ||
        g_hash_table_contains(self->requests, KEY(req->serial)));
    req->msg = dbus_message_ref(msg);
    req->timeout_id = g_timeout_add_seconds(AT_COMMAND_TIMEOUT_SEC,
        dbus_ext_request_timeout, req);
    g_hash_table_insert(self->requests, KEY(req->serial), req);

    if (!self->dispatch(self->radio, req->serial, command)) {
        g_hash_table_remove(self->requests, KEY(req->serial));
        return dbus_message_new_error(msg, DBUS_ERROR_FAILED,
            "Failed to send AT command");
    }
    return NULL;
}

static const GDBusMethodTable at_command_methods[] = {
    { GDBUS_ASYNC_METHOD("SendCommand",
        GDBUS_ARGS({ "command", "s" }),
        GDBUS_ARGS({ "response", "s" }),
        dbus_ext_at_command_send) },
    { }
};

static const GDBusSignalTable at_command_signals[] = {
    { }
};

static
DBusMessage*
dbus_ext_ims_get_properties(
    DBusConnection* conn,
    DBusMessage* msg,
    void* data)
{
    DBusExt* self = data;
    DBusMessage* reply = dbus_message_new_method_return(msg);
    DBusMessageIter it, dict;

    dbus_message_iter_init_append(reply, &it);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY,
        OFONO_PROPERTIES_ARRAY_SIGNATURE, &dict);
    ofono_dbus_dict_append(&dict, IMS_BEARER, DBUS_TYPE_STRING,
        &self->bearer);
    ofono_dbus_dict_append(&dict, IMS_WFC_PREFERENCE, DBUS_TYPE_STRING,
        &self->wfc_preference);
    dbus_message_iter_close_container(&it, &dict);
    return reply;
}

static const GDBusMethodTable ims_methods[] = {
    { GDBUS_METHOD("GetProperties",
        NULL, GDBUS_ARGS({ "properties", "a{sv}" }),
        dbus_ext_ims_get_properties) },
    { }
};

static const GDBusSignalTable ims_signals[] = {
    { GDBUS_SIGNAL("PropertyChanged",
        GDBUS_ARGS({ "name", "s" }, { "value", "v" })) },
    { }
};

static
void
dbus_ext_update_bearer(
    DBusExt* self)
{
    const char* bearer = mtk_util_ims_bearer(self->reg_state,
        self->capability, self->eireg_wifi);

    if (strcmp(self->bearer, bearer) != 0) {
        self->bearer = bearer;
        if (self->modem) {
            ofono_dbus_signal_property_changed(ofono_dbus_get_connection(),
                self->path, IMS_INTERFACE, IMS_BEARER, DBUS_TYPE_STRING,
                &self->bearer);
        }
    }
}

void
dbus_ext_handle_ims_registration_info(
    DBusExt* self,
    int register_state,
    int capability)
{
    if (self) {
        self->reg_state = register_state;
        self->capability = capability;
        dbus_ext_update_bearer(self);
    }
}

void
dbus_ext_set_wfc_preference(
    DBusExt* self,
    guint preference)
{
    const char* name = mtk_util_wfc_preference_name(preference);

    if (self && strcmp(self->wfc_preference, name) != 0) {
        self->wfc_preference = name;
        if (self->modem) {
            ofono_dbus_signal_property_changed(ofono_dbus_get_connection(),
                self->path, IMS_INTERFACE, IMS_WFC_PREFERENCE,
                DBUS_TYPE_STRING, &self->wfc_preference);
        }
    }
}

void
dbus_ext_handle_eireg(
    DBusExt* self,
    const gint32* info,
    gsize count)
{
    if (self) {
        self->eireg_wifi = mtk_util_eireg_wifi(info, count) ? 1 : 0;
        /* The newer of the two reports wins: see mtk_util.h */
        self->capability = mtk_util_ims_capability_eireg(self->capability,
            info, count);
        dbus_ext_update_bearer(self);
    }
}

/*
 * A call over IMS says which bearer IMS is on, like +EIREG, and is the
 * newer report when it comes: after an oFono restart the modem sends
 * +EIREG only on its next change, and Bearer stayed "" while calls went
 * over Wi-Fi (brax3, 28 Nov 2026).
 */
static
void
dbus_ext_set_ims_wifi(
    DBusExt* self,
    int wifi)
{
    if (self && wifi >= 0) {
        self->eireg_wifi = wifi;
        self->capability = mtk_util_ims_capability_wifi(self->capability,
            wifi);
        dbus_ext_update_bearer(self);
    }
}

void
dbus_ext_handle_call_rat(
    DBusExt* self,
    int domain,
    int rat)
{
    dbus_ext_set_ims_wifi(self, mtk_util_call_rat_wifi(domain, rat));
}

/*
 * The Wi-Fi calling PDN coming up or going down says the same, and is
 * the only report of it where the modem never sends +EIREG: Bearer
 * stayed "" through a call over Wi-Fi (Titan Pocket, 28 Nov 2026).
 */
void
dbus_ext_handle_wfc_pdn_state(
    DBusExt* self,
    const gint32* values,
    gsize count,
    int slot_index)
{
    dbus_ext_set_ims_wifi(self, mtk_util_wfc_pdn_wifi(values, count,
        slot_index));
}

static
void
dbus_ext_modem_update(
    DBusExt* self)
{
    struct ofono_modem* modem = self->watch->modem;

    if (self->modem != modem) {
        DBusConnection* conn = ofono_dbus_get_connection();

        if (self->modem) {
            /* The old modem may be gone, don't touch it */
            if (self->dispatch) {
                g_dbus_unregister_interface(conn, self->path,
                    AT_COMMAND_INTERFACE);
                g_dbus_unregister_interface(conn, self->path,
                    AT_COMMAND_INTERFACE_COMPAT);
            }
            g_dbus_unregister_interface(conn, self->path, IMS_INTERFACE);
            self->modem = NULL;
        }
        if (modem) {
            /* AT commands only where the modem takes them */
            if (!self->dispatch) {
                DBG("%s: no AT commands", self->path);
            } else if (g_dbus_register_interface(conn, self->path,
                AT_COMMAND_INTERFACE, at_command_methods, at_command_signals,
                NULL, self, NULL)) {
                ofono_modem_add_interface(modem, AT_COMMAND_INTERFACE);
                if (g_dbus_register_interface(conn, self->path,
                    AT_COMMAND_INTERFACE_COMPAT, at_command_methods,
                    at_command_signals, NULL, self, NULL)) {
                    ofono_modem_add_interface(modem,
                        AT_COMMAND_INTERFACE_COMPAT);
                } else {
                    DBG("Failed to register %s",
                        AT_COMMAND_INTERFACE_COMPAT);
                }
            } else {
                DBG("Failed to register AT command interface");
            }
            if (g_dbus_register_interface(conn, self->path,
                IMS_INTERFACE, ims_methods, ims_signals, NULL, self, NULL)) {
                ofono_modem_add_interface(modem, IMS_INTERFACE);
                self->modem = modem;
            } else {
                DBG("Failed to register %s", IMS_INTERFACE);
            }
        }
    }
}

static
void
dbus_ext_modem_changed(
    struct ofono_watch* watch,
    void* data)
{
    dbus_ext_modem_update(data);
}

DBusExt*
dbus_ext_new(
    MtkRadioExt* radio,
    const char* slot,
    AtCommandDispatchFunc dispatch)
{
    char* path = mtk_util_modem_path(slot);

    /* No dispatch: the IMS interface without the AT command one */
    if (radio && path) {
        DBusExt* self = g_new0(DBusExt, 1);

        self->radio = radio;
        self->dispatch = dispatch;
        self->path = path;
        self->bearer = "";
        self->eireg_wifi = -1;
        self->wfc_preference = "";
        self->requests = g_hash_table_new_full(g_direct_hash, g_direct_equal,
            NULL, dbus_ext_request_free);
        self->watch = ofono_watch_new(path);
        self->modem_watch_id = ofono_watch_add_modem_changed_handler(
            self->watch, dbus_ext_modem_changed, self);
        dbus_ext_modem_update(self);
        return self;
    }

    ofono_warn("Unexpected slot format: %s", slot ? slot : "(null)");
    g_free(path);
    return NULL;
}

void
dbus_ext_free(
    DBusExt* self)
{
    if (self) {
        GHashTableIter it;
        gpointer value;

        ofono_watch_remove_handler(self->watch, self->modem_watch_id);

        /* Don't leave the callers waiting */
        g_hash_table_iter_init(&it, self->requests);
        while (g_hash_table_iter_next(&it, NULL, &value)) {
            DBusExtRequest* req = value;

            g_dbus_send_message(ofono_dbus_get_connection(),
                dbus_message_new_error(req->msg, DBUS_ERROR_FAILED,
                    "Modem is gone"));
        }
        g_hash_table_destroy(self->requests);

        if (self->modem) {
            if (self->dispatch) {
                g_dbus_unregister_interface(ofono_dbus_get_connection(),
                    self->path, AT_COMMAND_INTERFACE);
                g_dbus_unregister_interface(ofono_dbus_get_connection(),
                    self->path, AT_COMMAND_INTERFACE_COMPAT);
            }
            g_dbus_unregister_interface(ofono_dbus_get_connection(),
                self->path, IMS_INTERFACE);
            if (self->watch->modem == self->modem) {
                if (self->dispatch) {
                    ofono_modem_remove_interface(self->modem,
                        AT_COMMAND_INTERFACE);
                    ofono_modem_remove_interface(self->modem,
                        AT_COMMAND_INTERFACE_COMPAT);
                }
                ofono_modem_remove_interface(self->modem, IMS_INTERFACE);
            }
        }
        ofono_watch_unref(self->watch);
        g_free(self->path);
        g_free(self);
    }
}

gboolean
dbus_ext_handle_atci_response(
    DBusExt* self,
    guint32 serial,
    gboolean ok,
    const void* response_data,
    gsize len)
{
    DBusExtRequest* req = self ? g_hash_table_lookup(self->requests,
        KEY(serial)) : NULL;
    DBusMessage* reply;
    char* response;

    if (!req) {
        DBG("No DBus message found for serial %u", serial);
        return FALSE;
    }

    if (!ok || (!response_data && len)) {
        dbus_ext_request_fail(req, "AT command failed");
        return TRUE;
    }

    response = mtk_util_at_response_text(response_data, len);
    reply = dbus_message_new_method_return(req->msg);
    dbus_message_append_args(reply, DBUS_TYPE_STRING, &response,
        DBUS_TYPE_INVALID);
    g_dbus_send_message(ofono_dbus_get_connection(), reply);
    g_free(response);
    g_hash_table_remove(self->requests, KEY(serial));
    return TRUE;
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
