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

#ifndef FAKE_GBINDER_H
#define FAKE_GBINDER_H

#include <glib.h>

/*
 * A libgbinder that talks to nobody. Every transaction is kept with what
 * was written into it, one token per value: "i5" an int32, "b1" a bool,
 * "s'x'" a String (s- for null), "y0a0b" a byte[], "o<iface>" a local
 * object, "{" and "}" around a parcelable. Local objects can be handed
 * transactions as the modem would send them.
 */
typedef struct fake_tx {
    char* iface;   /* the client's interface */
    guint code;
    char* args;    /* the tokens, space separated */
    gboolean oneway;
    gboolean cancelled;
    gulong id;
} FakeTx;

/* The services the service manager knows, NULL terminated */
extern const char* const* fake_services;

/* What gbinder_client_transact_sync_reply reports */
extern int fake_sync_status;

/* Makes gbinder_client_transact fail, as a dead service would */
extern gboolean fake_fail_transact;

/* What went out, oldest first */
extern GPtrArray* fake_txs;

void fake_gbinder_reset(void);
const FakeTx* fake_last_tx(void);

/* The serial of a transaction, its first int32 */
gint32 fake_tx_serial(const FakeTx* tx);

/* Calls the live local object for iface, returns the status it sets */
int fake_deliver(const char* iface, guint code, const void* data, gsize len);
guint fake_local_objects(void);

/* dbus_ext: the AT command dispatcher, and the last ATCI response */
typedef gboolean (*FakeAtDispatch)(void* radio, guint32 serial,
    const char* command);
extern FakeAtDispatch fake_at_dispatch;
extern void* fake_at_radio;
extern guint32 fake_atci_serial;
extern gboolean fake_atci_ok;
extern char* fake_atci_text;

#endif /* FAKE_GBINDER_H */

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
