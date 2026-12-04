#include <gio/gio.h>
#include <glib.h>
#include <glib/gprintf.h>
#include <locale.h>
#include <math.h>
#include <pulse/glib-mainloop.h>
#include <pulse/pulseaudio.h>
#include <pulse/timeval.h>
#include <signal.h>

#define PROGRAM_NAME "pa-notify"
#ifndef PROGRAM_VERSION
#define PROGRAM_VERSION "dev"
#endif
#define DEFAULT_DEBUG FALSE
#define URGENCY_DEFAULT 0
#define TIMEOUT_DEFAULT -1
#define RECONNECT_MAX_ATTEMPT 3u

#define NOTIFICATIONS_NAME "org.freedesktop.Notifications"
#define NOTIFICATIONS_PATH "/org/freedesktop/Notifications"
#define NOTIFICATIONS_IFACE "org.freedesktop.Notifications"

typedef struct _Context
{
    GMainLoop* gloop;
    pa_glib_mainloop* pa_loop;
    pa_mainloop_api* api;
    pa_context* context;
    pa_time_event* reconnect_event;
    GDBusConnection* bus;
    guint name_watch_id;
    guint32 notify_id;
    gint volume;
    guint reconnect_attempts;

} Context;

static gboolean
pa_connect(Context* c);
static void
schedule_reconnect(Context* context, const gchar* reason);

static struct config
{
    gboolean debug;
    gboolean version;
    gint timeout;
    gint urgency;
} config = {
    DEFAULT_DEBUG,
    FALSE,
    TIMEOUT_DEFAULT,
    URGENCY_DEFAULT,
};

static GOptionEntry option_entries[] = {
    { "debug", 'd', 0, G_OPTION_ARG_NONE, &config.debug, "Enable/disable debug information", NULL },
    { "timeout",
      't',
      0,
      G_OPTION_ARG_INT,
      &config.timeout,
      "Notification timeout in seconds (-1 - default notification timeout, 0 - notification never "
      "expires)",
      NULL },
    { "urgency",
      'u',
      0,
      G_OPTION_ARG_INT,
      &config.urgency,
      "Notification urgency (0 - low, 1 - normal, 2 - critical)",
      NULL },
    { "version", 'v', 0, G_OPTION_ARG_NONE, &config.version, "Show version and exit", NULL },
    { NULL }
};

void
context_init(Context* context)
{
    context->gloop = NULL;
    context->pa_loop = NULL;
    context->api = NULL;
    context->context = NULL;
    context->reconnect_event = NULL;
    context->bus = NULL;
    context->name_watch_id = 0;
    context->notify_id = 0;
    context->volume = -2;
    context->reconnect_attempts = 0;
}

void
context_free(Context* context)
{
    if (context->context) {
        pa_context_unref(context->context);
        context->context = NULL;
    }

    if (context->reconnect_event && context->api) {
        context->api->time_free(context->reconnect_event);
        context->reconnect_event = NULL;
    }

    if (context->name_watch_id) {
        g_bus_unwatch_name(context->name_watch_id);
        context->name_watch_id = 0;
    }

    if (context->bus) {
        g_object_unref(context->bus);
        context->bus = NULL;
    }

    if (context->pa_loop) {
        pa_signal_done();
        pa_glib_mainloop_free(context->pa_loop);
    }

    if (context->gloop) {
        g_main_loop_unref(context->gloop);
    }
}

static const gchar*
notify_icon(gint volume)
{
    if (volume < 0) {
        return "audio-volume-muted-symbolic";
    } else if (volume >= 66) {
        return "audio-volume-high-symbolic";
    } else if (volume >= 33) {
        return "audio-volume-medium-symbolic";
    } else {
        return "audio-volume-low-symbolic";
    }
}

typedef struct _NotifyCallData
{
    Context* context;
    gint volume;
} NotifyCallData;

static void
notify_reply_callback(GObject* source, GAsyncResult* result, gpointer user_data)
{
    NotifyCallData* data = (NotifyCallData*)user_data;
    GError* error = NULL;
    GVariant* reply;

    reply = g_dbus_connection_call_finish((GDBusConnection*)source, result, &error);
    if (reply == NULL) {
        g_warning("Failed to show notification: %s", error->message);
        g_error_free(error);
        data->context->notify_id = 0;
    } else {
        guint32 id = 0;
        g_variant_get(reply, "(u)", &id);
        data->context->notify_id = id;
        data->context->volume = data->volume;
        g_variant_unref(reply);
    }

    g_free(data);
}

static void
notify_message(Context* context, const gchar* summary, const gchar* icon, gint volume)
{
    NotifyCallData* data;
    GVariantBuilder builder;

    data = g_new(NotifyCallData, 1);
    data->context = context;
    data->volume = volume;

    g_variant_builder_init(&builder, G_VARIANT_TYPE("(susssasa{sv}i)"));
    g_variant_builder_add(&builder, "s", PROGRAM_NAME);
    g_variant_builder_add(&builder, "u", context->notify_id);
    g_variant_builder_add(&builder, "s", icon);
    g_variant_builder_add(&builder, "s", summary);
    g_variant_builder_add(&builder, "s", "");
    g_variant_builder_open(&builder, G_VARIANT_TYPE("as"));
    g_variant_builder_close(&builder);
    g_variant_builder_open(&builder, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&builder, "{sv}", "urgency", g_variant_new_byte((guchar)config.urgency));
    if (volume >= 0) {
        g_variant_builder_add(&builder, "{sv}", "value", g_variant_new_int32(volume));
    }
    g_variant_builder_close(&builder);
    g_variant_builder_add(&builder, "i", config.timeout);

    // Async on purpose: a synchronous D-Bus call would block the main loop
    // for up to 25 seconds if the notification daemon is dying, making
    // pa-notify ignore SIGTERM/SIGINT during that window (issue #7).
    g_dbus_connection_call(context->bus,
                           NOTIFICATIONS_NAME,
                           NOTIFICATIONS_PATH,
                           NOTIFICATIONS_IFACE,
                           "Notify",
                           g_variant_builder_end(&builder),
                           G_VARIANT_TYPE("(u)"),
                           G_DBUS_CALL_FLAGS_NONE,
                           -1,
                           NULL,
                           notify_reply_callback,
                           data);
}

static void
name_vanished_callback(GDBusConnection* connection G_GNUC_UNUSED,
                       const gchar* name G_GNUC_UNUSED,
                       gpointer user_data)
{
    Context* context = (Context*)user_data;

    // The notification daemon went away (e.g. it was restarted): the stored
    // notification id is no longer valid, use a fresh one next time.
    context->notify_id = 0;
}

static gboolean
notify_bus_init(Context* context)
{
    GError* error = NULL;

    context->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (context->bus == NULL) {
        g_warning("Cannot connect to session bus: %s", error->message);
        g_error_free(error);
        return FALSE;
    }

    context->name_watch_id = g_bus_watch_name_on_connection(context->bus,
                                                            NOTIFICATIONS_NAME,
                                                            G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                            NULL,
                                                            name_vanished_callback,
                                                            context,
                                                            NULL);
    return TRUE;
}

static void
sink_info_callback(pa_context* c G_GNUC_UNUSED,
                   const pa_sink_info* i,
                   int eol G_GNUC_UNUSED,
                   void* userdata)
{
    static gchar summery[255];
    float f_volume;
    gint volume;
    Context* context = (Context*)userdata;

    g_debug("Sink info");
    if (i) {
        if (i->mute) {
            volume = -1;
            g_sprintf(summery, "Volume muted");
        } else {
            f_volume = (float)pa_cvolume_avg(&(i->volume)) / (float)PA_VOLUME_NORM;
            f_volume *= 100.0f;
            g_sprintf(summery, "Volume");
            volume = (int)ceil(f_volume);
        }

        if (context->volume != volume) {
            notify_message(context, summery, notify_icon(volume), volume);
        }
    }
}

static void
subscribe_callback(pa_context* c, pa_subscription_event_type_t type, uint32_t idx, void* userdata)
{
    pa_operation* op = NULL;
    unsigned facility = type & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;

    g_debug("New event");
    switch (facility) {
        case PA_SUBSCRIPTION_EVENT_SINK:
            op = pa_context_get_sink_info_by_index(c, idx, sink_info_callback, userdata);
            break;
        default:
            g_debug("Unexpected event");
            break;
    }

    if (op) {
        pa_operation_unref(op);
    }
}

static void
reconnect_callback(pa_mainloop_api* api,
                   pa_time_event* event,
                   const struct timeval* tv G_GNUC_UNUSED,
                   void* userdata)
{
    Context* context = (Context*)userdata;

    api->time_free(event);
    context->reconnect_event = NULL;

    if (!pa_connect(context)) {
        schedule_reconnect(context, "cannot create PulseAudio context");
    }
}

static void
schedule_reconnect(Context* context, const gchar* reason)
{
    struct timeval tv;
    guint delay_sec;

    if (context->context) {
        pa_context_unref(context->context);
        context->context = NULL;
    }

    if (context->reconnect_event) {
        return;
    }

    delay_sec = 1u << MIN(context->reconnect_attempts, RECONNECT_MAX_ATTEMPT);
    context->reconnect_attempts++;

    pa_gettimeofday(&tv);
    pa_timeval_add(&tv, (pa_usec_t)delay_sec * PA_USEC_PER_SEC);

    g_warning("Connection lost: %s. Trying to reconnect in %u second(s)...", reason, delay_sec);
    context->reconnect_event =
      context->api->time_new(context->api, &tv, reconnect_callback, context);
}

static void
context_state_callback(pa_context* c, void* userdata)
{
    switch (pa_context_get_state(c)) {
        case PA_CONTEXT_CONNECTING:
        case PA_CONTEXT_AUTHORIZING:
        case PA_CONTEXT_SETTING_NAME:
            break;

        case PA_CONTEXT_READY:
            g_info("PulseAudio connection established.\n");
            ((Context*)userdata)->reconnect_attempts = 0;
            // Subscribe to sink events from the server. This is how we get
            // volume change notifications from the server.
            pa_context_set_subscribe_callback(c, subscribe_callback, userdata);
            pa_operation* subscribe_op =
              pa_context_subscribe(c, PA_SUBSCRIPTION_MASK_SINK, NULL, NULL);
            if (subscribe_op) {
                pa_operation_unref(subscribe_op);
            }
            break;

        case PA_CONTEXT_TERMINATED:
            g_warning("PulseAudio connection terminated.\n");
            schedule_reconnect(userdata, "connection terminated");
            break;

        case PA_CONTEXT_FAILED:
        default:
            g_warning("Connection failure: %s\n", pa_strerror(pa_context_errno(c)));
            schedule_reconnect(userdata, pa_strerror(pa_context_errno(c)));
            break;
    }
}

static void
exit_signal_callback(pa_mainloop_api* api G_GNUC_UNUSED,
                     pa_signal_event* e G_GNUC_UNUSED,
                     int sig G_GNUC_UNUSED,
                     void* userdata)
{
    Context* context = (Context*)userdata;

    if (context->gloop) {
        g_main_loop_quit(context->gloop);
    }
}

static gboolean
pa_connect(Context* c)
{
    if (!(c->context = pa_context_new(c->api, PROGRAM_NAME))) {
        g_warning("pa_context_new failed");
        return FALSE;
    }

    if (pa_context_connect(c->context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) < 0) {
        g_warning("pa_context_connect failed: %s", pa_strerror(pa_context_errno(c->context)));
        pa_context_unref(c->context);
        c->context = NULL;
        return FALSE;
    }
    g_debug("pa_context_connect");

    pa_context_set_state_callback(c->context, context_state_callback, c);
    g_debug("pa_context_set_state_callback");

    return TRUE;
}

gboolean
pa_init(Context* c)
{
    // Integrate PulseAudio into the GLib main loop: this keeps the default
    // GMainContext iterating, so libnotify's D-Bus proxy tracks notification
    // daemon restarts (NameOwnerChanged signals) instead of pointing at a
    // dead daemon forever.
    if (!(c->pa_loop = pa_glib_mainloop_new(NULL))) {
        g_warning("pa_glib_mainloop_new failed");
        return FALSE;
    }
    g_debug("pa_glib_mainloop_new");

    c->api = pa_glib_mainloop_get_api(c->pa_loop);
    if (!(c->gloop = g_main_loop_new(NULL, FALSE))) {
        g_warning("g_main_loop_new failed");
        return FALSE;
    }
    g_debug("g_main_loop_new");

    if (pa_signal_init(c->api) != 0) {
        g_warning("pa_signal_init failed");
        return FALSE;
    }
    g_debug("pa_mainloop_get_api");

    if (!pa_signal_new(SIGINT, exit_signal_callback, c)) {
        g_warning("pa_signal_new SIGINT failed");
        return FALSE;
    }
    if (!pa_signal_new(SIGTERM, exit_signal_callback, c)) {
        g_warning("pa_signal_new SIGTERN failed");
        return FALSE;
    }
    signal(SIGPIPE, SIG_IGN);
    g_debug("pa_signal_new SIGINT SIGTERM");

    if (!pa_connect(c)) {
        schedule_reconnect(c, "initial connection failed");
    }

    return TRUE;
}

static gboolean
options_init(int argc, char* argv[])
{

    GError* error = NULL;
    GOptionContext* option_context;

    option_context = g_option_context_new(NULL);
    g_option_context_add_main_entries(option_context, option_entries, PROGRAM_NAME);

    if (g_option_context_parse(option_context, &argc, &argv, &error) == FALSE) {
        g_warning("Cannot parse command line arguments: %s", error->message);
        g_error_free(error);
        g_option_context_free(option_context);
        return FALSE;
    }

    g_option_context_free(option_context);
    if (config.debug == TRUE)
        g_log_set_handler(NULL, G_LOG_LEVEL_DEBUG, g_log_default_handler, NULL);
    else
        g_log_set_handler(NULL,
                          G_LOG_LEVEL_INFO | G_LOG_LEVEL_WARNING | G_LOG_LEVEL_CRITICAL |
                            G_LOG_LEVEL_ERROR,
                          g_log_default_handler,
                          NULL);

    if (config.timeout > 0) {
        config.timeout *= 1000;
    }

    if (config.urgency > 2 || config.urgency < 0) {
        g_warning("Invalid value '%d' for 'urgency' option. Valid values are: 0 (low), 1 (normal), "
                  "2 (critical)",
                  config.urgency);
        return FALSE;
    }

    return TRUE;
}

int
main(int argc, char* argv[])
{
    Context context;

    setlocale(LC_ALL, "");

    g_return_val_if_fail(options_init(argc, argv), 1);
    g_info("Options have been initialized");

    if (config.version) {
        g_printf("pa-notify %s\n", PROGRAM_VERSION);
        return 0;
    }

    context_init(&context);
    if (!notify_bus_init(&context)) {
        context_free(&context);
        return 1;
    }
    g_info("Notify has been initialized");

    if (!pa_init(&context)) {
        g_warning("Cannot initialize PulseAudio");
        context_free(&context);
        return 1;
    }
    g_info("PulseAudio has been initialized");

    g_info("Run loop");
    g_main_loop_run(context.gloop);
    g_info("Stop loop");

    context_free(&context);

    return 0;
}
