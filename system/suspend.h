/*
 *  Copyright Mathew Dennis
 *  Ai assisted code
 */

#ifndef SUSPEND_H
#define SUSPEND_H

#include <glib.h>

#include "wifi.h"

G_BEGIN_DECLS

void request_sleep (WiFi *wifi, guint wake_seconds);

G_END_DECLS

#endif
