/*
 * Copyright Mathew Dennis
 * Ai assisted code
 */

#include <string.h>

#include <gio/gio.h>

#include "bus.h"
#include "config.h"
#include "suspend.h"
#include "../common/utils.h"

#define POWER_STATE_FILE   "/sys/power/state"
#define RTC_WAKEALARM_FILE "/sys/class/rtc/rtc0/wakealarm"
#define RTC_EPOCH_FILE     "/sys/class/rtc/rtc0/since_epoch"
#define RCU_NORMAL_FILE    "/sys/kernel/rcu_normal"
#define RCU_EXPEDITED_FILE "/sys/kernel/rcu_expedited"
#define POWER_SUPPLY_DIR   "/sys/class/power_supply"
#define USB_GADGET_UDC     "/sys/kernel/config/usb_gadget/g1/UDC"
#define PLATFORM_DEVICES   "/sys/bus/platform/devices"
#define USB_CONTROLLER     ".ssusb"

/* Let the D-Bus reply of the "suspend" request go out before freezing */
#define SLEEP_DELAY_MS     200
#define SLEEP_MIN_SECONDS  10
#define USB_LPM_TRIES      30

/* Values to restore after resume */
static char *saved_rcu_normal = NULL;
static char *saved_rcu_expedited = NULL;
static char *saved_usb_dir = NULL;
static char *saved_usb_mode = NULL;
static char *saved_usb_control = NULL;
static char *saved_usb_udc = NULL;

static WiFi *sleep_wifi = NULL;
static guint sleep_seconds = 0;
static guint sleep_id = 0;

static char *
read_value (const char *filename)
{
    char *value = NULL;

    if (!g_file_get_contents (filename, &value, NULL, NULL))
        return NULL;

    return g_strstrip (value);
}

static char *
usb_read (const char *name)
{
    g_autofree char *filename = g_build_filename (saved_usb_dir, name, NULL);

    return read_value (filename);
}

static void
usb_write (const char *name,
           const char *value)
{
    g_autofree char *filename = g_build_filename (saved_usb_dir, name, NULL);

    write_to_file (filename, value);
}

static char *
find_usb_controller (void)
{
    g_autoptr (GDir) dir = g_dir_open (PLATFORM_DEVICES, 0, NULL);
    const char *name;

    if (dir == NULL)
        return NULL;

    while ((name = g_dir_read_name (dir)) != NULL) {
        if (g_str_has_suffix (name, USB_CONTROLLER))
            return g_build_filename (PLATFORM_DEVICES, name, NULL);
    }
    return NULL;
}

/* rcu_normal=1 (set by Android init) makes cpufreq_suspend() stall 5-10s */
static void
prepare_rcu (void)
{
    saved_rcu_normal = read_value (RCU_NORMAL_FILE);
    saved_rcu_expedited = read_value (RCU_EXPEDITED_FILE);

    write_to_file (RCU_NORMAL_FILE, "0");
    write_to_file (RCU_EXPEDITED_FILE, "1");
}

static void
restore_rcu (void)
{
    if (saved_rcu_normal != NULL)
        write_to_file (RCU_NORMAL_FILE, saved_rcu_normal);
    if (saved_rcu_expedited != NULL)
        write_to_file (RCU_EXPEDITED_FILE, saved_rcu_expedited);

    g_clear_pointer (&saved_rcu_normal, g_free);
    g_clear_pointer (&saved_rcu_expedited, g_free);
}

static gboolean
prepare_wifi (WiFi *wifi)
{
#ifdef WIFI_ENABLED
    if (wifi == NULL)
        return TRUE;

    if (!wifi_ensure_wowlan (wifi)) {
        g_warning ("Suspend: WiFi preparation failed");
        return FALSE;
    }
    g_message ("Suspend: WiFi ready");
#endif
    return TRUE;
}

/* Charger connected (USB, wall or wireless): no battery to save */
static gboolean
is_charging (void)
{
    g_autoptr (GDir) dir = g_dir_open (POWER_SUPPLY_DIR, 0, NULL);
    const char *name;

    if (dir == NULL)
        return FALSE;

    while ((name = g_dir_read_name (dir)) != NULL) {
        g_autofree char *type_file = g_build_filename (
            POWER_SUPPLY_DIR, name, "type", NULL
        );
        g_autofree char *online_file = NULL;
        g_autofree char *type = read_value (type_file);
        g_autofree char *online = NULL;

        /* Other supplies (battery, fuelgauge) have no "online" property */
        if (type == NULL ||
            !(g_str_has_prefix (type, "USB") ||
              g_str_has_prefix (type, "Wireless") ||
              g_strcmp0 (type, "Mains") == 0))
            continue;

        online_file = g_build_filename (
            POWER_SUPPLY_DIR, name, "online", NULL
        );
        online = read_value (online_file);

        if (g_strcmp0 (online, "1") == 0)
            return TRUE;
    }
    return FALSE;
}

static gboolean
prepare_usb (void)
{
    g_autofree char *initial_status = NULL;
    guint i;

    saved_usb_dir = find_usb_controller ();
    if (saved_usb_dir == NULL) {
        g_message ("Suspend: no USB controller");
        return TRUE;
    }

    saved_usb_mode = usb_read ("mode");

    /* USB host (OTG device attached): don't switch it off */
    if (g_strcmp0 (saved_usb_mode, "host") == 0) {
        g_message ("Suspend: USB host mode");
        g_clear_pointer (&saved_usb_dir, g_free);
        g_clear_pointer (&saved_usb_mode, g_free);
        return FALSE;
    }

    initial_status = usb_read ("power/runtime_status");
    if (g_strcmp0 (initial_status, "suspended") == 0) {
        g_message ("Suspend: USB already suspended");
        g_clear_pointer (&saved_usb_dir, g_free);
        g_clear_pointer (&saved_usb_mode, g_free);
        return TRUE;
    }

    saved_usb_udc = read_value (USB_GADGET_UDC);
    saved_usb_control = usb_read ("power/control");

    /* "mode" must be none, else vbus stays active and blocks suspend.
     * power/wakeup is left enabled: plugging a cable wakes the device. */
    write_to_file (USB_GADGET_UDC, "\n");
    usb_write ("power/control", "auto");
    usb_write ("mode", "none");

    for (i = 0; i < USB_LPM_TRIES; i++) {
        g_autofree char *status = usb_read ("power/runtime_status");

        if (g_strcmp0 (status, "suspended") == 0) {
            g_message ("Suspend: USB ready");
            return TRUE;
        }
        g_usleep (100 * 1000);
    }

    g_warning ("Suspend: USB preparation failed");
    return FALSE;
}

static void
restore_usb (void)
{
    if (saved_usb_dir == NULL)
        return;

    if (saved_usb_control != NULL)
        usb_write ("power/control", saved_usb_control);
    if (saved_usb_mode != NULL)
        usb_write ("mode", saved_usb_mode);
    if (saved_usb_udc != NULL && *saved_usb_udc != '\0')
        write_to_file (USB_GADGET_UDC, saved_usb_udc);

    g_clear_pointer (&saved_usb_dir, g_free);
    g_clear_pointer (&saved_usb_mode, g_free);
    g_clear_pointer (&saved_usb_control, g_free);
    g_clear_pointer (&saved_usb_udc, g_free);
}

static gint64
rtc_now (void)
{
    g_autofree char *value = read_value (RTC_EPOCH_FILE);

    return value != NULL ? g_ascii_strtoll (value, NULL, 10) : 0;
}

static gboolean
arm_rtc (guint seconds)
{
    g_autofree char *relative = g_strdup_printf ("+%u", seconds);
    g_autofree char *armed = NULL;

    /* "+N" is added to an already armed alarm: always clear first */
    write_to_file (RTC_WAKEALARM_FILE, "0");

    if (!write_to_file (RTC_WAKEALARM_FILE, relative))
        return FALSE;

    armed = read_value (RTC_WAKEALARM_FILE);

    return armed != NULL && *armed != '\0';
}

static gboolean
do_sleep (gpointer user_data)
{
    gboolean slept = FALSE;
    gint64 start = 0;
    gint64 wake_time = 0;
    gint64 remaining = 0;

    sleep_id = 0;

    if (is_charging ()) {
        g_message ("Suspend: charger connected");
        return G_SOURCE_REMOVE;
    }

    prepare_rcu ();

    if (prepare_wifi (sleep_wifi) && prepare_usb () && arm_rtc (sleep_seconds)) {
        g_message ("Suspend: sleeping for %u seconds", sleep_seconds);
        start = rtc_now ();
        wake_time = start + sleep_seconds;
        /* Blocks until resume, fails if the kernel aborted the suspend */
        slept = write_to_file (POWER_STATE_FILE, "mem");
        /* Woken by something else than the RTC (modem, power key...) */
        remaining = wake_time - rtc_now ();
        if (slept)
            g_message ("Suspend: resumed after %" G_GINT64_FORMAT
                       " s of %u s requested, %s",
                       rtc_now () - start,
                       sleep_seconds,
                       remaining > 0 ? "woken early" : "on time");
        else
            g_message ("Suspend: aborted");
    }

    write_to_file (RTC_WAKEALARM_FILE, "0");
    restore_usb ();
    restore_rcu ();

    if (slept)
        bus_resumed (bus_get_default (), remaining > 0 ? remaining : 0);

    return G_SOURCE_REMOVE;
}

/**
 * request_sleep:
 *
 * Suspend to RAM and wake up with the RTC after @wake_seconds.
 * Returns immediately, suspend is done from the main loop.
 *
 * @param wifi: a #WiFi, NULL if not available
 * @param wake_seconds: RTC wake interval
 */
void
request_sleep (WiFi  *wifi,
               guint  wake_seconds)
{
    if (sleep_id != 0 || wake_seconds < SLEEP_MIN_SECONDS)
        return;

    sleep_wifi = wifi;
    sleep_seconds = wake_seconds;
    sleep_id = g_timeout_add (SLEEP_DELAY_MS, do_sleep, NULL);
}