/*
 * macro-editor - a GTK4/libinput macro editor for Linux.
 *
 * Macros replay a key from a selected input device on a virtual uinput device.
 * Macros are persisted in a GKeyFile and can be triggered from the window or
 * from a global keyboard shortcut (X11). If the program is not running as
 * root it re-execs itself through pkexec (or sudo) so it can write /dev/uinput.
 */

#define _POSIX_C_SOURCE 200809L

#include <gtk/gtk.h>
#include <libevdev/libevdev.h>
#include <libevdev/libevdev-uinput.h>
#include <linux/input.h>
#include <gio/gioerror.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef HAVE_X11
#include <X11/Xlib.h>
#include <X11/X.h>
#endif

#define APP_VERSION "2.0.0"
#define APP_ID "io.github.connorlake.MacroEditor"
#define APP_TITLE "Macro Editor"
#define RESPONSE_CLEAR (-7000)

#define MAX_MACROS 64
#define CONFIG_DIR_NAME "macro-editor"
#define CONFIG_FILE_NAME "macros.conf"

#define GROUP_CONFIG "config"
#define GROUP_MACROS "macros"

typedef struct {
    char *path;
    char *name;
    char *display;
} Device;

typedef struct {
    guint id;
    char *name;
    char *device_path;
    int keycode;
    int delay_ms;
    gboolean active;
    guint keyval;
    GdkModifierType mods;

    /* Runtime state (never persisted). */
    gint running;
    GThread *thread;
    struct libevdev_uinput *uinput;
    char *uinput_devnode;
} Macro;

typedef struct {
    Macro macros[MAX_MACROS];
    int count;
    guint next_id;
} MacroStore;

typedef struct {
    char *config_path;
    gboolean no_elevate;
    uid_t original_uid;
    gid_t original_gid;
} Options;

static MacroStore g_store;
static Device *g_devices;
static int g_device_count;
static char *g_config_path;
static GtkWidget *g_list_box;
static GtkWidget *g_status_label;
static GtkWidget *g_main_window;
static GMutex g_runtime_lock; /* initialized in main with g_mutex_init */
static GHashTable *g_uinput_nodes; /* paths of live uinput devices */
static uid_t g_orig_uid = 0;
static gid_t g_orig_gid = 0;

static gboolean g_hotkeys_active;

/* Forward declarations. */
static void rebuild_macro_list(void);
static void show_macro_dialog(GtkWindow *parent, Macro *existing);
static gboolean run_hotkey_capture(GtkWindow *parent, guint *keyval, GdkModifierType *mods);
static void show_error(GtkWidget *parent, const char *format, ...);
static void on_toggle_clicked(GtkButton *button, gpointer user_data);
static void on_edit_clicked(GtkButton *button, gpointer user_data);
static void on_delete_clicked(GtkButton *button, gpointer user_data);
static void on_hotkey_clicked(GtkButton *button, gpointer user_data);
static void on_choose_key_clicked(GtkButton *button, gpointer user_data);
static void on_set_hotkey_clicked(GtkButton *button, gpointer user_data);

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static void set_status(const char *format, ...)
{
    char *message;
    va_list ap;

    va_start(ap, format);
    message = g_strdup_vprintf(format, ap);
    va_end(ap);

    if (g_status_label != NULL)
        gtk_label_set_text(GTK_LABEL(g_status_label), message);
    else
        g_printerr("%s\n", message);

    g_free(message);
}

static const char *key_name(int keycode)
{
    const char *name = libevdev_event_code_get_name(EV_KEY, (unsigned int)keycode);
    return name != NULL ? name : "Unknown";
}

static const char *device_name_for_path(const char *path)
{
    for (int i = 0; i < g_device_count; i++) {
        if (g_strcmp0(g_devices[i].path, path) == 0)
            return g_devices[i].name[0] != '\0' ? g_devices[i].name : g_devices[i].path;
    }
    return path;
}

static char *macro_detail_string(const Macro *m)
{
    char *key = g_strdup_printf("%s (%d)", key_name(m->keycode), m->keycode);
    char *detail = g_strdup_printf("%s  ·  %s  ·  every %d ms",
                                  device_name_for_path(m->device_path), key, m->delay_ms);
    g_free(key);
    return detail;
}

static Macro *macro_find(guint id)
{
    for (int i = 0; i < g_store.count; i++) {
        if (g_store.macros[i].id == id)
            return &g_store.macros[i];
    }
    return NULL;
}

static gboolean device_supports_key(const char *path, int keycode)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return FALSE;

    unsigned long bits[128];
    memset(bits, 0, sizeof(bits));
    gboolean supported = ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) == 0;
    close(fd);

    if (!supported)
        return FALSE;

    unsigned int bits_per_word = sizeof(unsigned long) * 8;
    if (keycode < 0 || (unsigned int)keycode / bits_per_word >= sizeof(bits) / sizeof(bits[0]))
        return FALSE;
    return (bits[keycode / bits_per_word] & (1UL << (keycode % bits_per_word))) != 0;
}

/* ------------------------------------------------------------------------- */
/* uinput device tracking (so we do not list our own output devices as input) */
/* ------------------------------------------------------------------------- */

static void uinput_nodes_add(const char *devnode)
{
    g_mutex_lock(&g_runtime_lock);
    if (g_uinput_nodes != NULL && devnode != NULL)
        g_hash_table_add(g_uinput_nodes, g_strdup(devnode));
    g_mutex_unlock(&g_runtime_lock);
}

static void uinput_nodes_remove(const char *devnode)
{
    g_mutex_lock(&g_runtime_lock);
    if (g_uinput_nodes != NULL && devnode != NULL)
        g_hash_table_remove(g_uinput_nodes, (gpointer)devnode);
    g_mutex_unlock(&g_runtime_lock);
}

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

static char *default_config_path(void)
{
    const char *dir = g_get_user_config_dir();
    return g_build_filename(dir, CONFIG_DIR_NAME, CONFIG_FILE_NAME, NULL);
}

static void save_config_chown(void)
{
    if (geteuid() != 0 || g_orig_uid == 0 || g_orig_gid == 0)
        return;

    /* Keep the config owned by the invoking user when we were elevated. */
    chown(g_config_path, g_orig_uid, g_orig_gid);

    char *dir = g_path_get_dirname(g_config_path);
    if (dir != NULL) {
        chown(dir, g_orig_uid, g_orig_gid);
        g_free(dir);
    }
}

static gboolean save_config(void)
{
    GKeyFile *kf = g_key_file_new();
    gboolean ok;

    g_key_file_set_int64(kf, GROUP_CONFIG, "next-id", (gint64)g_store.next_id);
    g_key_file_set_int64(kf, GROUP_MACROS, "count", g_store.count);

    for (int i = 0; i < g_store.count; i++) {
        const Macro *m = &g_store.macros[i];
        char *group = g_strdup_printf("macro-%u", m->id);

        g_key_file_set_string(kf, group, "name", m->name);
        g_key_file_set_string(kf, group, "device", m->device_path);
        g_key_file_set_int64(kf, group, "key", m->keycode);
        g_key_file_set_int64(kf, group, "delay", m->delay_ms);
        g_key_file_set_boolean(kf, group, "active", m->active);
        if (m->keyval != 0) {
            g_key_file_set_int64(kf, group, "hotkey-keyval", (gint64)m->keyval);
            g_key_file_set_int64(kf, group, "hotkey-mods", (gint64)m->mods);
        }
        g_free(group);
    }

    char *dir = g_path_get_dirname(g_config_path);
    if (dir != NULL) {
        g_mkdir_with_parents(dir, 0755);
        g_free(dir);
    }

    GError *err = NULL;
    ok = g_key_file_save_to_file(kf, g_config_path, &err);
    if (ok)
        save_config_chown();
    else {
        g_printerr("Failed to save %s: %s\n", g_config_path, err != NULL ? err->message : "unknown error");
        g_clear_error(&err);
        set_status("Configuration could not be saved.");
    }

    g_key_file_free(kf);
    return ok;
}

static gboolean load_config(void)
{
    GKeyFile *kf = g_key_file_new();
    GError *err = NULL;

    if (!g_file_test(g_config_path, G_FILE_TEST_EXISTS))
        return TRUE; /* First run. */

    if (!g_key_file_load_from_file(kf, g_config_path, G_KEY_FILE_NONE, &err)) {
        g_clear_error(&err);
        g_key_file_free(kf);
        set_status("Could not read configuration; starting with an empty list.");
        return FALSE;
    }

    g_store.count = 0;
    g_store.next_id = 1;

    gsize n_groups = 0;
    gchar **groups = g_key_file_get_groups(kf, &n_groups);
    for (gsize i = 0; i < n_groups; i++) {
        const char *group = groups[i];
        guint id;

        if (!g_str_has_prefix(group, "macro-"))
            continue;
        id = (guint)strtoul(group + 6, NULL, 10);
        if (id == 0 || id >= MAX_MACROS || g_store.count >= MAX_MACROS)
            continue;

        char *name = g_key_file_get_string(kf, group, "name", NULL);
        char *device = g_key_file_get_string(kf, group, "device", NULL);
        gint64 key = g_key_file_get_int64(kf, group, "key", NULL);
        gint64 delay = g_key_file_get_int64(kf, group, "delay", NULL);
        gboolean active = g_key_file_get_boolean(kf, group, "active", NULL);
        gint64 keyval = g_key_file_get_int64(kf, group, "hotkey-keyval", NULL);
        gint64 mods = g_key_file_get_int64(kf, group, "hotkey-mods", NULL);

        if (name == NULL || device == NULL || key <= 0 || delay < 0) {
            g_free(name);
            g_free(device);
            continue;
        }

        Macro *m = &g_store.macros[g_store.count++];
        m->id = id;
        m->name = g_strdup(name);
        m->device_path = g_strdup(device);
        m->keycode = (int)key;
        m->delay_ms = (int)delay;
        m->active = active;
        m->keyval = keyval != 0 ? (guint)keyval : 0;
        m->mods = (GdkModifierType)mods;
        m->running = 0;
        m->thread = NULL;
        m->uinput = NULL;
        m->uinput_devnode = NULL;

        if (id >= g_store.next_id)
            g_store.next_id = id + 1;

        g_free(name);
        g_free(device);
    }
    g_strfreev(groups);
    g_key_file_free(kf);
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/* Device enumeration                                                        */
/* ------------------------------------------------------------------------- */

static void devices_free(void)
{
    for (int i = 0; i < g_device_count; i++) {
        g_free(g_devices[i].path);
        g_free(g_devices[i].name);
        g_free(g_devices[i].display);
    }
    g_free(g_devices);
    g_devices = NULL;
    g_device_count = 0;
}

static gboolean is_uinput_node(const char *path)
{
    if (g_uinput_nodes == NULL)
        return FALSE;
    return g_hash_table_contains(g_uinput_nodes, path);
}

static void refresh_devices(void)
{
    devices_free();

    DIR *dir = opendir("/dev/input");
    if (dir == NULL) {
        set_status("Cannot open /dev/input: %s", strerror(errno));
        return;
    }

    struct dirent **entries = NULL;
    int count = scandir("/dev/input", &entries, NULL, alphasort);
    if (count < 0) {
        g_printerr("scandir(/dev/input): %s\n", strerror(errno));
        closedir(dir);
        set_status("Cannot enumerate /dev/input: %s", strerror(errno));
        return;
    }

    Device *devices = calloc((size_t)(count > 0 ? count : 1), sizeof(*devices));
    int n = 0;

    for (int i = 0; i < count; i++) {
        const char *filename = entries[i]->d_name;
        int fd;

        if (strncmp(filename, "event", 5) != 0)
            continue;

        char *path = g_build_filename("/dev/input", filename, NULL);
        fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            g_printerr("Cannot open %s: %s\n", path, strerror(errno));
            g_free(path);
            continue;
        }

        char name[512];
        name[0] = '\0';
        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0)
            name[0] = '\0';

        unsigned long key_bits[128];
        memset(key_bits, 0, sizeof(key_bits));
        gboolean has_keys = ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) == 0;
        if (has_keys) {
            for (size_t b = 0; b < sizeof(key_bits) / sizeof(key_bits[0]); b++) {
                if (key_bits[b] != 0)
                    break;
                if (b == sizeof(key_bits) / sizeof(key_bits[0]) - 1)
                    has_keys = FALSE;
            }
        }

        close(fd);

        if (!has_keys || is_uinput_node(path)) {
            g_free(path);
            continue;
        }

        devices[n].path = path;
        devices[n].name = g_strdup(name[0] != '\0' ? name : "(unnamed)");
        devices[n].display = g_strdup(devices[n].name);
        n++;
    }

    for (int i = 0; i < count; i++)
        free(entries[i]);
    free(entries);
    closedir(dir);

    g_devices = devices;
    g_device_count = n;

    if (n == 0)
        set_status("No usable input devices found in /dev/input.");
    else
        set_status("Found %d input device%s.", n, n == 1 ? "" : "s");
}

/* ------------------------------------------------------------------------- */
/* Macro runtime (one thread per macro)                                       */
/* ------------------------------------------------------------------------- */

static gboolean macro_write_event(Macro *m, int value)
{
    if (m->uinput == NULL)
        return -1;
    if (libevdev_uinput_write_event(m->uinput, EV_KEY, m->keycode, value) != 0)
        return -1;
    if (libevdev_uinput_write_event(m->uinput, EV_SYN, SYN_REPORT, 0) != 0)
        return -1;
    return 0;
}

static void macro_sleep(int ms, gint *running)
{
    if (ms <= 0)
        ms = 1;

    gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;
    while (g_atomic_int_get(running)) {
        gint64 remaining_us = deadline - g_get_monotonic_time();
        if (remaining_us <= 0)
            break;
        g_usleep(remaining_us > 10000 ? 10000 : remaining_us);
    }
}

typedef struct {
    guint id;
    char *error;
} MacroError;

static gboolean macro_error_idle(gpointer data)
{
    MacroError *e = data;
    Macro *m = macro_find(e->id);

    if (m != NULL) {
        g_atomic_int_set(&m->running, 0);
        if (m->thread != NULL) {
            g_thread_join(m->thread);
            m->thread = NULL;
        }
        rebuild_macro_list();
        set_status(e->error);
    }

    g_free(e->error);
    g_free(e);
    return G_SOURCE_REMOVE;
}

static gpointer macro_thread_fn(gpointer data)
{
    Macro *m = data;
    int fd = -1;
    struct libevdev *dev = NULL;
    struct libevdev_uinput *uidev = NULL;
    const char *devnode = NULL;
    gchar *error = NULL;
    gboolean ok = TRUE;

    fd = open(m->device_path, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        error = g_strdup_printf("Cannot open device %s: %s", m->device_path, strerror(errno));
        ok = FALSE;
        goto cleanup;
    }

    if (libevdev_new_from_fd(fd, &dev) < 0) {
        error = g_strdup_printf("Cannot read device %s: %s", m->device_path, strerror(errno));
        ok = FALSE;
        goto cleanup;
    }

    if (libevdev_uinput_create_from_device(dev, LIBEVDEV_UINPUT_OPEN_MANAGED, &uidev) < 0) {
        error = g_strdup_printf("Cannot create a virtual input device for %s (check /dev/uinput access).",
                               m->device_path);
        ok = FALSE;
        goto cleanup;
    }

    m->uinput = uidev;
    devnode = libevdev_uinput_get_devnode(uidev);
    if (devnode != NULL)
        uinput_nodes_add(devnode);

    libevdev_free(dev);
    dev = NULL;
    close(fd);
    fd = -1;

    while (g_atomic_int_get(&m->running)) {
        if (macro_write_event(m, 1) < 0 || macro_write_event(m, 0) < 0) {
            error = g_strdup_printf("Failed to send events for '%s'.", m->name);
            ok = FALSE;
            g_atomic_int_set(&m->running, 0);
            break;
        }
        macro_sleep(m->delay_ms, &m->running);
    }

    /* Never leave a key logically pressed. */
    if (m->uinput != NULL)
        macro_write_event(m, 0);

cleanup:
    if (m->uinput != NULL) {
        if (devnode != NULL)
            uinput_nodes_remove(devnode);
        libevdev_uinput_destroy(m->uinput);
        m->uinput = NULL;
    }
    if (dev != NULL)
        libevdev_free(dev);
    if (fd >= 0)
        close(fd);
    g_atomic_int_set(&m->running, 0);

    if (!ok) {
        MacroError *e = g_new0(MacroError, 1);
        e->id = m->id;
        e->error = error != NULL ? error : g_strdup("Macro failed.");
        g_idle_add(macro_error_idle, e);
    }

    return NULL;
}

static gboolean macro_start(Macro *m)
{
    if (g_atomic_int_get(&m->running))
        return TRUE;
    if (m->thread != NULL)
        return TRUE;

    g_atomic_int_set(&m->running, 1);
    m->thread = g_thread_new("macro-runner", macro_thread_fn, m);
    if (m->thread == NULL) {
        g_atomic_int_set(&m->running, 0);
        set_status("Failed to start the macro thread.");
        return FALSE;
    }
    return TRUE;
}

static void macro_stop_thread(Macro *m)
{
    if (m->thread == NULL) {
        g_atomic_int_set(&m->running, 0);
        return;
    }

    g_atomic_int_set(&m->running, 0);
    g_thread_join(m->thread);
    m->thread = NULL;
    g_atomic_int_set(&m->running, 0);
}

static void macro_set_active(Macro *m, gboolean active)
{
    if (active) {
        m->active = TRUE;
        if (!g_atomic_int_get(&m->running))
            macro_start(m);
    } else {
        m->active = FALSE;
        macro_stop_thread(m);
    }
}

static void macro_toggle(Macro *m)
{
    if (g_atomic_int_get(&m->running)) {
        macro_set_active(m, FALSE);
        set_status("Stopped “%s”.", m->name);
    } else {
        macro_set_active(m, TRUE);
        set_status("Started “%s”.", m->name);
    }

    save_config();
    rebuild_macro_list();
}

/* ------------------------------------------------------------------------- */
/* Hotkeys (X11 global grabs)                                                */
/* ------------------------------------------------------------------------- */

#ifdef HAVE_X11

typedef struct {
    guint id;
    guint keyval;
    GdkModifierType mods;
} HotkeySpec;

typedef struct {
    guint id;
    KeyCode keycode;
    unsigned int mods;
} HotkeyGrab;

typedef struct {
    Display *dpy;
    Window root;
    HotkeySpec *specs;
    int n_specs;
    HotkeySpec *pending_specs;
    int pending_n;
    HotkeyGrab *grabs;
    int n_grabs;
    unsigned long gen;
    unsigned long last_gen;
    GMutex lock;
    gboolean stop;
    GThread *thread;
} HotkeyBackend;

static HotkeyBackend g_hotkeys;

static unsigned int gdk_modifiers_to_x(GdkModifierType mods)
{
    unsigned int x = 0;
    if (mods & GDK_SHIFT_MASK)
        x |= ShiftMask;
    if (mods & GDK_LOCK_MASK)
        x |= LockMask;
    if (mods & GDK_CONTROL_MASK)
        x |= ControlMask;
    if (mods & GDK_ALT_MASK)
        x |= Mod1Mask;
    if (mods & GDK_SUPER_MASK)
        x |= Mod4Mask;
    if (mods & GDK_META_MASK)
        x |= Mod3Mask;
    if (mods & GDK_HYPER_MASK)
        x |= Mod5Mask;
    return x;
}

static gboolean hotkey_modifiers_match(unsigned int state, unsigned int mods)
{
    /* Ignore Caps Lock/Num Lock so hotkeys still work when they are toggled. */
    const unsigned int ignored = LockMask | Mod2Mask;
    return (state & (mods | ignored)) == mods;
}

static gboolean toggle_macro_idle(gpointer data)
{
    Macro *m = macro_find(GPOINTER_TO_UINT(data));
    if (m != NULL)
        macro_toggle(m);
    return G_SOURCE_REMOVE;
}

static gboolean hotkey_conflict_idle(gpointer data)
{
    (void)data;
    set_status("Some global hotkeys could not be registered (they may conflict with other applications).");
    return G_SOURCE_REMOVE;
}

static gboolean hotkeys_unavailable_idle(gpointer data)
{
    (void)data;
    set_status("Global hotkeys unavailable (X11 display not accessible).");
    return G_SOURCE_REMOVE;
}

static gpointer hotkey_thread_fn(gpointer data)
{
    HotkeyBackend *b = data;

    b->dpy = XOpenDisplay(NULL);
    if (b->dpy == NULL) {
        g_idle_add(hotkeys_unavailable_idle, NULL);
        return NULL;
    }
    b->root = DefaultRootWindow(b->dpy);

    while (!b->stop) {
        g_mutex_lock(&b->lock);

        if (b->gen != b->last_gen) {
            for (int i = 0; i < b->n_grabs; i++)
                XUngrabKey(b->dpy, b->grabs[i].keycode, b->grabs[i].mods, b->root);
            g_free(b->grabs);
            b->grabs = NULL;
            b->n_grabs = 0;

            HotkeySpec *old_specs = b->specs;
            b->specs = b->pending_specs;
            b->n_specs = b->pending_n;
            b->pending_specs = NULL;
            b->pending_n = 0;

            if (b->specs != NULL && b->n_specs > 0) {
                b->grabs = calloc((size_t)b->n_specs, sizeof(*b->grabs));
                if (b->grabs != NULL) {
                    int conflicts = 0;
                    for (int i = 0; i < b->n_specs; i++) {
                        KeyCode keycode = XKeysymToKeycode(b->dpy, (KeySym)b->specs[i].keyval);
                        if (keycode == 0) {
                            conflicts++;
                            continue;
                        }
                        unsigned int mods = gdk_modifiers_to_x(b->specs[i].mods);
                        if (XGrabKey(b->dpy, keycode, mods, b->root, False,
                                     GrabModeAsync, GrabModeAsync) != GrabSuccess) {
                            conflicts++;
                            continue;
                        }
                        b->grabs[b->n_grabs].id = b->specs[i].id;
                        b->grabs[b->n_grabs].keycode = keycode;
                        b->grabs[b->n_grabs].mods = mods;
                        b->n_grabs++;
                    }
                    if (conflicts > 0)
                        g_idle_add(hotkey_conflict_idle, NULL);
                }
            }
            g_free(old_specs);
            b->last_gen = b->gen;
        }

        g_mutex_unlock(&b->lock);

        while (XPending(b->dpy)) {
            XEvent event;
            XNextEvent(b->dpy, &event);

            if (event.type == KeyPress) {
                for (int i = 0; i < b->n_grabs; i++) {
                    if (event.xkey.keycode == b->grabs[i].keycode &&
                        hotkey_modifiers_match(event.xkey.state, b->grabs[i].mods)) {
                        g_idle_add(toggle_macro_idle, GUINT_TO_POINTER(b->grabs[i].id));
                        break;
                    }
                }
            }
        }

        struct pollfd pfd = {
            .fd = XConnectionNumber(b->dpy),
            .events = POLLIN,
            .revents = 0,
        };
        if (poll(&pfd, 1, 200) < 0 && errno != EINTR)
            break;
    }

    XCloseDisplay(b->dpy);
    b->dpy = NULL;
    return NULL;
}

static void hotkeys_request_update(void)
{
    if (!g_hotkeys_active)
        return;

    HotkeySpec *specs = NULL;
    int n = 0;

    for (int i = 0; i < g_store.count; i++) {
        Macro *m = &g_store.macros[i];
        if (m->keyval == 0)
            continue;

        HotkeySpec *tmp = realloc(specs, (size_t)(n + 1) * sizeof(*tmp));
        if (tmp == NULL)
            break;
        specs = tmp;
        specs[n].id = m->id;
        specs[n].keyval = m->keyval;
        specs[n].mods = m->mods & GDK_MODIFIER_MASK;
        n++;
    }

    g_mutex_lock(&g_hotkeys.lock);
    g_free(g_hotkeys.pending_specs);
    g_hotkeys.pending_specs = specs;
    g_hotkeys.pending_n = n;
    g_hotkeys.gen++;
    g_mutex_unlock(&g_hotkeys.lock);
}

static void hotkeys_start(void)
{
    if (!g_hotkeys_active)
        return;

    g_mutex_init(&g_hotkeys.lock);
    g_hotkeys.thread = g_thread_new("hotkeys", hotkey_thread_fn, &g_hotkeys);
}

static void hotkeys_stop(void)
{
    if (!g_hotkeys_active || g_hotkeys.thread == NULL)
        return;

    g_mutex_lock(&g_hotkeys.lock);
    g_hotkeys.stop = TRUE;
    g_mutex_unlock(&g_hotkeys.lock);

    g_thread_join(g_hotkeys.thread);
    g_hotkeys.thread = NULL;

    g_mutex_lock(&g_hotkeys.lock);
    g_free(g_hotkeys.specs);
    g_free(g_hotkeys.grabs);
    g_free(g_hotkeys.pending_specs);
    g_hotkeys.specs = NULL;
    g_hotkeys.grabs = NULL;
    g_hotkeys.pending_specs = NULL;
    g_hotkeys.n_specs = 0;
    g_hotkeys.n_grabs = 0;
    g_mutex_unlock(&g_hotkeys.lock);
    g_mutex_clear(&g_hotkeys.lock);
}

static gboolean hotkeys_available(void)
{
    if (!HAVE_X11)
        return FALSE;
    if (getenv("WAYLAND_DISPLAY") != NULL)
        return FALSE;
    return getenv("DISPLAY") != NULL;
}

#else /* !HAVE_X11 */

static void hotkeys_request_update(void) {}
static gboolean hotkeys_available(void) { return FALSE; }
static void hotkeys_start(void) {}
static void hotkeys_stop(void) {}

#endif /* HAVE_X11 */

/* ------------------------------------------------------------------------- */
/* Macro list UI                                                             */
/* ------------------------------------------------------------------------- */

static void build_macro_row(Macro *m)
{
    GtkWidget *row = gtk_list_box_row_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_top(box, 8);
    gtk_widget_set_margin_bottom(box, 8);
    gtk_widget_set_margin_start(box, 8);
    gtk_widget_set_margin_end(box, 8);

    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(text, TRUE);

    char *name_markup = g_markup_printf_escaped("<b>%s</b>", m->name);
    GtkWidget *name = gtk_label_new(name_markup);
    g_free(name_markup);
    gtk_label_set_xalign(GTK_LABEL(name), 0.0f);
    gtk_box_append(GTK_BOX(text), name);

    char *detail = macro_detail_string(m);
    GtkWidget *detail_label = gtk_label_new(detail);
    g_free(detail);
    gtk_label_set_xalign(GTK_LABEL(detail_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(detail_label), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(text), detail_label);

    gtk_box_append(GTK_BOX(box), text);

    char *hotkey_text;
    if (m->keyval != 0)
        hotkey_text = g_strdup_printf("Hotkey: %s", gtk_accelerator_name(m->keyval, m->mods));
    else
        hotkey_text = g_strdup("Hotkey: (click to set)");
    GtkWidget *hotkey_button = gtk_button_new_with_label(hotkey_text);
    g_free(hotkey_text);
    g_signal_connect(hotkey_button, "clicked", G_CALLBACK(on_hotkey_clicked), GUINT_TO_POINTER(m->id));
    gtk_box_append(GTK_BOX(box), hotkey_button);

    GtkWidget *toggle = gtk_button_new_with_label(g_atomic_int_get(&m->running) ? "Stop" : "Start");
    g_signal_connect(toggle, "clicked", G_CALLBACK(on_toggle_clicked), GUINT_TO_POINTER(m->id));
    gtk_box_append(GTK_BOX(box), toggle);

    GtkWidget *edit = gtk_button_new_with_label("Edit");
    g_signal_connect(edit, "clicked", G_CALLBACK(on_edit_clicked), GUINT_TO_POINTER(m->id));
    gtk_box_append(GTK_BOX(box), edit);

    GtkWidget *delete_button = gtk_button_new_with_label("Delete");
    g_signal_connect(delete_button, "clicked", G_CALLBACK(on_delete_clicked), GUINT_TO_POINTER(m->id));
    gtk_box_append(GTK_BOX(box), delete_button);

    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
    gtk_list_box_insert(GTK_LIST_BOX(g_list_box), row, -1);
}

static void rebuild_macro_list(void)
{
    if (g_list_box == NULL)
        return;

    gtk_list_box_remove_all(GTK_LIST_BOX(g_list_box));

    if (g_store.count == 0) {
        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_set_margin_start(box, 12);
        gtk_widget_set_margin_end(box, 12);
        gtk_widget_set_margin_top(box, 12);
        gtk_widget_set_margin_bottom(box, 12);
        GtkWidget *label = gtk_label_new("No macros yet. Click “New Macro” to create one.");
        gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
        gtk_box_append(GTK_BOX(box), label);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
        gtk_list_box_insert(GTK_LIST_BOX(g_list_box), row, -1);
        return;
    }

    for (int i = 0; i < g_store.count; i++)
        build_macro_row(&g_store.macros[i]);
}

static void on_toggle_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    Macro *m = macro_find(GPOINTER_TO_UINT(user_data));
    if (m != NULL)
        macro_toggle(m);
}

static void on_edit_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    Macro *m = macro_find(GPOINTER_TO_UINT(user_data));
    if (m != NULL)
        show_macro_dialog(GTK_WINDOW(g_main_window), m);
}

static void remove_macro(guint id)
{
    /*
     * Macro threads hold pointers into the fixed array, so stop everything
     * before compacting and restart the surviving active macros.
     */
    for (int i = 0; i < g_store.count; i++)
        macro_stop_thread(&g_store.macros[i]);

    int idx = -1;
    for (int i = 0; i < g_store.count; i++) {
        if (g_store.macros[i].id == id) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return;

    g_free(g_store.macros[idx].name);
    g_free(g_store.macros[idx].device_path);
    g_free(g_store.macros[idx].uinput_devnode);
    g_store.macros[idx].name = NULL;
    g_store.macros[idx].device_path = NULL;
    g_store.macros[idx].uinput_devnode = NULL;

    for (int i = idx; i < g_store.count - 1; i++)
        g_store.macros[i] = g_store.macros[i + 1];
    g_store.count--;
    g_store.macros[g_store.count] = (Macro){0};

    for (int i = 0; i < g_store.count; i++) {
        if (g_store.macros[i].active)
            macro_start(&g_store.macros[i]);
    }
}

typedef struct {
    int response;
    GMainLoop *loop;
} DialogRunContext;

static void dialog_response_cb(GtkDialog *dialog, int response, gpointer data)
{
    DialogRunContext *ctx = data;
    (void)dialog;
    ctx->response = response;
    g_main_loop_quit(ctx->loop);
}

static void dialog_destroy_cb(GtkWidget *widget, gpointer data)
{
    DialogRunContext *ctx = data;
    (void)widget;

    if (ctx->response == 0)
        ctx->response = GTK_RESPONSE_CANCEL;
    g_main_loop_quit(ctx->loop);
}

/*
 * gtk_dialog_run() was removed in GTK 4; run a small nested loop instead.
 * The destroy handler is disconnected before returning so the caller can
 * destroy the dialog without touching freed state.
 */
static int dialog_run(GtkDialog *dialog)
{
    DialogRunContext *ctx = g_new0(DialogRunContext, 1);
    ctx->loop = g_main_loop_new(NULL, FALSE);

    g_signal_connect(dialog, "response", G_CALLBACK(dialog_response_cb), ctx);
    g_signal_connect(dialog, "destroy", G_CALLBACK(dialog_destroy_cb), ctx);

    gtk_window_present(GTK_WINDOW(dialog));
    g_main_loop_run(ctx->loop);
    g_main_loop_unref(ctx->loop);

    g_signal_handlers_disconnect_by_func(dialog, dialog_destroy_cb, ctx);

    int response = ctx->response;
    g_free(ctx);
    return response != 0 ? response : GTK_RESPONSE_CANCEL;
}

static void show_error(GtkWidget *parent, const char *format, ...)
{
    char *message;
    va_list ap;
    GtkWidget *dialog;

    va_start(ap, format);
    message = g_strdup_vprintf(format, ap);
    va_end(ap);

    dialog = gtk_dialog_new_with_buttons("Error", GTK_WINDOW(parent), GTK_DIALOG_MODAL,
                                                   "OK", GTK_RESPONSE_OK, NULL);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *label = gtk_label_new(message);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_box_append(GTK_BOX(content), label);
    gtk_window_present(GTK_WINDOW(dialog));
    dialog_run(GTK_DIALOG(dialog));
    gtk_window_destroy(GTK_WINDOW(dialog));
    g_free(message);
}

static void on_delete_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    guint id = GPOINTER_TO_UINT(user_data);
    Macro *m = macro_find(id);
    if (m == NULL)
        return;

    char *message = g_strdup_printf("Delete macro “%s”? This cannot be undone.", m->name);
    GtkWidget *dialog = gtk_dialog_new_with_buttons("Delete macro",
                                                   GTK_WINDOW(g_main_window),
                                                   GTK_DIALOG_MODAL, "Cancel", GTK_RESPONSE_CANCEL,
                                                   "Delete", GTK_RESPONSE_OK, NULL);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *label = gtk_label_new(message);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_box_append(GTK_BOX(content), label);
    gtk_window_present(GTK_WINDOW(dialog));

    gboolean delete_it = dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK;
    gtk_window_destroy(GTK_WINDOW(dialog));
    g_free(message);

    if (!delete_it)
        return;

    remove_macro(id);
    save_config();
    rebuild_macro_list();
    set_status("Macro deleted.");
}

static void on_hotkey_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    Macro *m = macro_find(GPOINTER_TO_UINT(user_data));
    if (m == NULL)
        return;

    guint keyval = m->keyval;
    GdkModifierType mods = m->mods;

    if (run_hotkey_capture(GTK_WINDOW(g_main_window), &keyval, &mods)) {
        m->keyval = keyval;
        m->mods = mods;
        save_config();
        hotkeys_request_update();
        rebuild_macro_list();
        set_status("Hotkey updated.");
    }
}

/* ------------------------------------------------------------------------- */
/* Hotkey capture (GTK)                                                      */
/* ------------------------------------------------------------------------- */

static gboolean is_modifier_keyval(guint keyval)
{
    switch (keyval) {
    case GDK_KEY_Shift_L:
    case GDK_KEY_Shift_R:
    case GDK_KEY_Control_L:
    case GDK_KEY_Control_R:
    case GDK_KEY_Alt_L:
    case GDK_KEY_Alt_R:
    case GDK_KEY_Super_L:
    case GDK_KEY_Super_R:
    case GDK_KEY_Hyper_L:
    case GDK_KEY_Hyper_R:
    case GDK_KEY_Meta_L:
    case GDK_KEY_Meta_R:
    case GDK_KEY_Caps_Lock:
    case GDK_KEY_Num_Lock:
    case GDK_KEY_ModeLock:
    case GDK_KEY_ISO_Lock:
        return TRUE;
    default:
        return FALSE;
    }
}

static GdkModifierType event_modifiers(GdkModifierType state)
{
    return (GdkModifierType)(state & (GDK_SHIFT_MASK | GDK_LOCK_MASK | GDK_CONTROL_MASK |
                                    GDK_ALT_MASK | GDK_SUPER_MASK | GDK_HYPER_MASK | GDK_META_MASK));
}

typedef struct {
    GtkWidget *dialog;
    guint keyval;
    GdkModifierType mods;
} HotkeyCapture;

static gboolean hotkey_capture_key_press(GtkWidget *widget, GdkEvent *event, gpointer data)
{
    HotkeyCapture *hc = data;
    guint keyval = gdk_key_event_get_keyval(event);
    (void)widget;

    if (keyval == GDK_KEY_Escape) {
        gtk_dialog_response(GTK_DIALOG(hc->dialog), GTK_RESPONSE_CANCEL);
        return TRUE;
    }
    if (is_modifier_keyval(keyval))
        return TRUE;

    hc->keyval = keyval;
    hc->mods = event_modifiers(gdk_event_get_modifier_state(event));
    gtk_dialog_response(GTK_DIALOG(hc->dialog), GTK_RESPONSE_OK);
    return TRUE;
}

static gboolean run_hotkey_capture(GtkWindow *parent, guint *keyval, GdkModifierType *mods)
{
    HotkeyCapture hc = {0};
    hc.dialog = gtk_dialog_new_with_buttons("Set hotkey", parent, GTK_DIALOG_MODAL,
                                           "Clear", RESPONSE_CLEAR,
                                           "Cancel", GTK_RESPONSE_CANCEL, NULL);
    gtk_window_set_transient_for(GTK_WINDOW(hc.dialog), parent);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(hc.dialog));
    GtkWidget *label = gtk_label_new("Press the key combination to use for this macro.\n"
                                     "Click Clear to remove the hotkey, or Esc to cancel.");
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_box_append(GTK_BOX(content), label);

    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Press a key combination…");
    gtk_box_append(GTK_BOX(content), entry);
    gtk_widget_set_size_request(entry, -1, 40);

    gtk_window_present(GTK_WINDOW(hc.dialog));
    gtk_widget_grab_focus(entry);
    g_signal_connect(entry, "key-press-event", G_CALLBACK(hotkey_capture_key_press), &hc);

    int response = dialog_run(GTK_DIALOG(hc.dialog));
    gtk_window_destroy(GTK_WINDOW(hc.dialog));

    if (response == GTK_RESPONSE_OK) {
        *keyval = hc.keyval;
        *mods = hc.mods;
        return TRUE;
    }
    if (response == RESPONSE_CLEAR) {
        *keyval = 0;
        *mods = 0;
        return TRUE;
    }
    return FALSE;
}

/* ------------------------------------------------------------------------- */
/* Macro dialog and key capture                                              */
/* ------------------------------------------------------------------------- */

typedef struct KeyCapture KeyCapture;

typedef struct {
    Macro *existing;
    GtkWidget *dialog;
    GtkWidget *name_entry;
    GtkWidget *device_dropdown;
    GtkStringList *device_model;
    GPtrArray *device_paths;
    GtkWidget *key_label;
    GtkWidget *hotkey_label;
    GtkWidget *save_button;
    GtkWidget *delay_spin;
    int keycode;
    guint keyval;
    GdkModifierType mods;
    KeyCapture *capture;
} MacroDialog;

struct KeyCapture {
    MacroDialog *md;
    GtkWidget *dialog;
    gboolean md_alive;
    gboolean dialog_alive;
    gboolean closing_from_idle;
    gboolean cancelled;
    gboolean done;
    int keycode;
    int error;
    char *device_path;
    GThread *thread;
};

static void update_key_label(MacroDialog *md)
{
    if (md->keycode > 0)
        gtk_label_set_text(GTK_LABEL(md->key_label), key_name(md->keycode));
    else
        gtk_label_set_text(GTK_LABEL(md->key_label), "—");
}

static void update_hotkey_label(MacroDialog *md)
{
    if (md->keyval != 0)
        gtk_label_set_text(GTK_LABEL(md->hotkey_label), gtk_accelerator_name(md->keyval, md->mods));
    else
        gtk_label_set_text(GTK_LABEL(md->hotkey_label), "(none)");
}

static void macro_dialog_refresh_save(MacroDialog *md)
{
    const char *name = gtk_editable_get_text(GTK_EDITABLE(md->name_entry));
    int selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(md->device_dropdown));
    gboolean valid = name != NULL && name[0] != '\0' && selected >= 0 && md->keycode > 0;

    if (valid) {
        const char *path = g_ptr_array_index(md->device_paths, (size_t)selected);
        valid = path != NULL && device_supports_key(path, md->keycode);
        if (!valid) {
            char *msg = g_strdup_printf("%s is not available on the selected device; re-capture the key.",
                                       key_name(md->keycode));
            gtk_label_set_text(GTK_LABEL(md->key_label), msg);
            g_free(msg);
        }
    }

    gtk_widget_set_sensitive(md->save_button, valid);
}

static void macro_name_changed(GtkEditable *editable, gpointer user_data)
{
    (void)editable;
    macro_dialog_refresh_save(user_data);
}

static void macro_device_changed(GtkDropDown *dropdown, gpointer user_data)
{
    MacroDialog *md = user_data;
    int selected = gtk_drop_down_get_selected(dropdown);

    if (selected < 0)
        return;

    const char *path = g_ptr_array_index(md->device_paths, (size_t)selected);
    if (path != NULL && md->keycode > 0 && !device_supports_key(path, md->keycode))
        md->keycode = 0;

    update_key_label(md);
    macro_dialog_refresh_save(md);
    (void)dropdown;
}

static gboolean macro_dialog_commit(MacroDialog *md)
{
    const char *name = gtk_editable_get_text(GTK_EDITABLE(md->name_entry));
    int selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(md->device_dropdown));

    if (name == NULL || name[0] == '\0') {
        show_error(md->dialog, "Please enter a name for the macro.");
        return FALSE;
    }
    if (selected < 0 || selected >= (int)md->device_paths->len) {
        show_error(md->dialog, "Please select an input device.");
        return FALSE;
    }
    if (md->keycode <= 0) {
        show_error(md->dialog, "Please choose the key that the macro should replay.");
        return FALSE;
    }

    const char *path = g_ptr_array_index(md->device_paths, (size_t)selected);
    if (!device_supports_key(path, md->keycode)) {
        show_error(md->dialog, "The selected key is not available on that device. Please re-capture it.");
        return FALSE;
    }

    for (int i = 0; i < g_store.count; i++) {
        Macro *other = &g_store.macros[i];
        if (md->existing != NULL && other->id == md->existing->id)
            continue;
        if (md->keyval != 0 && other->keyval == md->keyval &&
            (GdkModifierType)(other->mods & GDK_MODIFIER_MASK) == (GdkModifierType)(md->mods & GDK_MODIFIER_MASK)) {
            show_error(md->dialog, "That hotkey is already used by macro “%s”.", other->name);
            return FALSE;
        }
    }

    int delay_ms = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(md->delay_spin));

    if (md->existing != NULL) {
        Macro *m = md->existing;
        gboolean was_running = g_atomic_int_get(&m->running);

        if (was_running)
            macro_stop_thread(m);

        g_free(m->name);
        g_free(m->device_path);
        m->name = g_strdup(name);
        m->device_path = g_strdup(path);
        m->keycode = md->keycode;
        m->delay_ms = delay_ms;
        m->keyval = md->keyval;
        m->mods = md->mods;

        if (was_running)
            macro_start(m);
    } else {
        if (g_store.count >= MAX_MACROS) {
            show_error(md->dialog, "You can create at most %d macros.", MAX_MACROS);
            return FALSE;
        }

        Macro *m = &g_store.macros[g_store.count++];
        m->id = g_store.next_id++;
        m->name = g_strdup(name);
        m->device_path = g_strdup(path);
        m->keycode = md->keycode;
        m->delay_ms = delay_ms;
        m->keyval = md->keyval;
        m->mods = md->mods;
        m->active = TRUE;
        m->running = 0;
        m->thread = NULL;
        m->uinput = NULL;
        m->uinput_devnode = NULL;

        macro_start(m);
    }

    hotkeys_request_update();

    if (!save_config())
        set_status("Macro updated but the configuration could not be saved.");

    rebuild_macro_list();
    return TRUE;
}

static void macro_dialog_response(GtkDialog *dialog, int response, gpointer user_data)
{
    MacroDialog *md = user_data;
    (void)dialog;

    if (response == GTK_RESPONSE_OK || response == GTK_RESPONSE_ACCEPT) {
        if (!macro_dialog_commit(md))
            return;
    }

    gtk_window_destroy(GTK_WINDOW(md->dialog));
}

static void macro_dialog_destroy(GtkWidget *widget, gpointer user_data)
{
    MacroDialog *md = user_data;
    (void)widget;

    if (md->capture != NULL) {
        md->capture->md_alive = FALSE;
        g_atomic_int_set(&md->capture->cancelled, TRUE);
    }

    if (md->device_model != NULL)
        g_object_unref(md->device_model);
    if (md->device_paths != NULL)
        g_ptr_array_free(md->device_paths, TRUE);

    g_free(md);
}

static gboolean key_capture_done_idle(gpointer data);

static gpointer key_capture_thread_fn(gpointer data)
{
    KeyCapture *c = data;
    int fd = open(c->device_path, O_RDONLY | O_NONBLOCK);

    if (fd < 0) {
        g_atomic_int_set(&c->error, errno);
        g_atomic_int_set(&c->done, 1);
        g_idle_add(key_capture_done_idle, c);
        return NULL;
    }

    while (!g_atomic_int_get(&c->cancelled)) {
        struct pollfd pfd = {
            .fd = fd,
            .events = POLLIN,
            .revents = 0,
        };
        int poll_result = poll(&pfd, 1, 100);

        if (poll_result < 0) {
            if (errno == EINTR)
                continue;
            g_atomic_int_set(&c->error, errno);
            break;
        }
        if (poll_result == 0)
            continue;

        struct input_event event;
        ssize_t length = read(fd, &event, sizeof(event));
        if (length != sizeof(event)) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            g_atomic_int_set(&c->error, errno);
            break;
        }

        if (event.type == EV_KEY && event.value == 1) {
            g_atomic_int_set(&c->keycode, event.code);
            g_atomic_int_set(&c->done, 1);
            break;
        }
    }

    close(fd);
    g_idle_add(key_capture_done_idle, c);
    return NULL;
}

static gboolean key_capture_done_idle(gpointer data)
{
    KeyCapture *c = data;

    if (c->thread != NULL) {
        g_thread_join(c->thread);
        c->thread = NULL;
    }

    c->closing_from_idle = TRUE;
    if (c->dialog_alive && c->dialog != NULL)
        gtk_window_destroy(GTK_WINDOW(c->dialog));
    c->closing_from_idle = FALSE;

    if (c->md_alive && c->md != NULL) {
        if (c->cancelled) {
            /* Keep whatever key was selected before the capture started. */
        } else if (c->error != 0) {
            show_error(c->md->dialog, g_strdup_printf("Could not read the device: %s", strerror(c->error)));
        } else if (c->done) {
            c->md->keycode = c->keycode;
            update_key_label(c->md);
            macro_dialog_refresh_save(c->md);
        }
        if (c->md->capture == c)
            c->md->capture = NULL;
    }

    g_free(c->device_path);
    g_free(c);
    return G_SOURCE_REMOVE;
}

static void key_capture_destroy(GtkWidget *widget, gpointer data)
{
    KeyCapture *c = data;
    (void)widget;

    c->dialog_alive = FALSE;
    if (!c->closing_from_idle)
        g_atomic_int_set(&c->cancelled, TRUE);
}

static void key_capture_cancel_clicked(GtkButton *button, gpointer data)
{
    KeyCapture *c = data;
    (void)button;
    g_atomic_int_set(&c->cancelled, TRUE);
    if (c->dialog_alive && c->dialog != NULL)
        gtk_window_destroy(GTK_WINDOW(c->dialog));
}

static gboolean key_capture_dialog_key_press(GtkWidget *widget, GdkEvent *event, gpointer data)
{
    KeyCapture *c = data;
    guint keyval = gdk_key_event_get_keyval(event);
    (void)widget;

    if (keyval == GDK_KEY_Escape) {
        g_atomic_int_set(&c->cancelled, TRUE);
        if (c->dialog_alive && c->dialog != NULL)
            gtk_window_destroy(GTK_WINDOW(c->dialog));
        return TRUE;
    }
    return FALSE;
}

static void start_key_capture(GtkWindow *parent, MacroDialog *md)
{
    int selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(md->device_dropdown));
    if (selected < 0 || selected >= (int)md->device_paths->len) {
        show_error(GTK_WIDGET(parent), "Please select a device first.");
        return;
    }

    const char *path = g_ptr_array_index(md->device_paths, (size_t)selected);
    if (path == NULL)
        return;

    KeyCapture *c = g_new0(KeyCapture, 1);
    c->md = md;
    c->md_alive = TRUE;
    c->dialog_alive = TRUE;
    c->device_path = g_strdup(path);
    c->thread = g_thread_new("key-capture", key_capture_thread_fn, c);

    GtkWidget *dialog = gtk_dialog_new_with_buttons("Capture key", parent, GTK_DIALOG_MODAL,
                                                   "Cancel", GTK_RESPONSE_CANCEL, NULL);
    c->dialog = dialog;
    gtk_window_set_transient_for(GTK_WINDOW(dialog), parent);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    char *message = g_strdup_printf("Press the key you want to replay on:\n%s", path);
    GtkWidget *label = gtk_label_new(message);
    g_free(message);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_box_append(GTK_BOX(content), label);
    gtk_box_append(GTK_BOX(content), gtk_label_new("The macro dialog will update once a key is pressed."));

    gtk_window_present(GTK_WINDOW(dialog));
    g_signal_connect(dialog, "destroy", G_CALLBACK(key_capture_destroy), c);
    g_signal_connect(dialog, "key-press-event", G_CALLBACK(key_capture_dialog_key_press), c);

    GtkWidget *cancel = gtk_dialog_add_button(GTK_DIALOG(dialog), "Cancel", GTK_RESPONSE_CANCEL);
    g_signal_connect(cancel, "clicked", G_CALLBACK(key_capture_cancel_clicked), c);

    md->capture = c;
}

static void show_macro_dialog(GtkWindow *parent, Macro *existing)
{
    MacroDialog *md = g_new0(MacroDialog, 1);
    md->existing = existing;
    md->keycode = existing != NULL ? existing->keycode : 0;
    md->keyval = existing != NULL ? existing->keyval : 0;
    md->mods = existing != NULL ? existing->mods : 0;

    md->dialog = gtk_dialog_new_with_buttons(existing != NULL ? "Edit Macro" : "New Macro",
                                           parent, GTK_DIALOG_MODAL,
                                           "Cancel", GTK_RESPONSE_CANCEL, NULL);
    gtk_window_set_transient_for(GTK_WINDOW(md->dialog), parent);
    gtk_window_set_default_size(GTK_WINDOW(md->dialog), 560, 380);
    gtk_dialog_set_default_response(GTK_DIALOG(md->dialog), GTK_RESPONSE_OK);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(md->dialog));
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_widget_set_margin_start(grid, 12);
    gtk_widget_set_margin_end(grid, 12);
    gtk_widget_set_margin_top(grid, 12);
    gtk_widget_set_margin_bottom(grid, 12);
    gtk_box_append(GTK_BOX(content), grid);

    GtkWidget *name_label = gtk_label_new("Name");
    gtk_label_set_xalign(GTK_LABEL(name_label), 0.0f);
    gtk_grid_attach(GTK_GRID(grid), name_label, 0, 0, 1, 1);

    md->name_entry = gtk_entry_new();
    if (existing != NULL) {
        gtk_editable_set_text(GTK_EDITABLE(md->name_entry), existing->name);
    } else {
        char *default_name = g_strdup_printf("Macro %d", g_store.count + 1);
        gtk_editable_set_text(GTK_EDITABLE(md->name_entry), default_name);
        g_free(default_name);
    }
    gtk_widget_set_hexpand(md->name_entry, TRUE);
    gtk_grid_attach(GTK_GRID(grid), md->name_entry, 1, 0, 1, 1);
    g_signal_connect(md->name_entry, "changed", G_CALLBACK(macro_name_changed), md);

    GtkWidget *device_label = gtk_label_new("Device");
    gtk_label_set_xalign(GTK_LABEL(device_label), 0.0f);
    gtk_grid_attach(GTK_GRID(grid), device_label, 0, 1, 1, 1);

    md->device_dropdown = gtk_drop_down_new(NULL, NULL);
    gtk_widget_set_hexpand(md->device_dropdown, TRUE);
    gtk_grid_attach(GTK_GRID(grid), md->device_dropdown, 1, 1, 1, 1);

    GtkWidget *key_label_widget = gtk_label_new("Key");
    gtk_label_set_xalign(GTK_LABEL(key_label_widget), 0.0f);
    gtk_grid_attach(GTK_GRID(grid), key_label_widget, 0, 2, 1, 1);

    GtkWidget *key_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    md->key_label = gtk_label_new("—");
    gtk_label_set_xalign(GTK_LABEL(md->key_label), 0.0f);
    gtk_box_append(GTK_BOX(key_row), md->key_label);

    GtkWidget *choose_key = gtk_button_new_with_label("Choose…");
    g_signal_connect(choose_key, "clicked", G_CALLBACK(on_choose_key_clicked), md);
    gtk_box_append(GTK_BOX(key_row), choose_key);
    gtk_widget_set_hexpand(md->key_label, TRUE);
    gtk_grid_attach(GTK_GRID(grid), key_row, 1, 2, 1, 1);

    GtkWidget *delay_label = gtk_label_new("Delay (ms)");
    gtk_label_set_xalign(GTK_LABEL(delay_label), 0.0f);
    gtk_grid_attach(GTK_GRID(grid), delay_label, 0, 3, 1, 1);

    md->delay_spin = gtk_spin_button_new_with_range(0, 600000, 10);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(md->delay_spin), 0);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(md->delay_spin),
                             existing != NULL ? existing->delay_ms : 100);
    gtk_grid_attach(GTK_GRID(grid), md->delay_spin, 1, 3, 1, 1);

    GtkWidget *hotkey_label_widget = gtk_label_new("Hotkey");
    gtk_label_set_xalign(GTK_LABEL(hotkey_label_widget), 0.0f);
    gtk_grid_attach(GTK_GRID(grid), hotkey_label_widget, 0, 4, 1, 1);

    GtkWidget *hotkey_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    md->hotkey_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(md->hotkey_label), 0.0f);
    gtk_box_append(GTK_BOX(hotkey_row), md->hotkey_label);

    GtkWidget *set_hotkey = gtk_button_new_with_label("Set…");
    g_signal_connect(set_hotkey, "clicked", G_CALLBACK(on_set_hotkey_clicked), md);
    gtk_box_append(GTK_BOX(hotkey_row), set_hotkey);
    gtk_widget_set_hexpand(md->hotkey_label, TRUE);
    gtk_grid_attach(GTK_GRID(grid), hotkey_row, 1, 4, 1, 1);

    md->save_button = gtk_dialog_add_button(GTK_DIALOG(md->dialog),
                                          existing != NULL ? "Save" : "Add", GTK_RESPONSE_OK);

    refresh_devices();

    md->device_model = gtk_string_list_new(NULL);
    md->device_paths = g_ptr_array_new_with_free_func(g_free);
    for (int i = 0; i < g_device_count; i++) {
        gtk_string_list_append(md->device_model, g_devices[i].display);
        g_ptr_array_add(md->device_paths, g_strdup(g_devices[i].path));
    }
    gtk_drop_down_set_model(GTK_DROP_DOWN(md->device_dropdown), G_LIST_MODEL(md->device_model));

    int selected = -1;
    if (existing != NULL) {
        for (int i = 0; i < g_device_count; i++) {
            if (g_strcmp0(g_devices[i].path, existing->device_path) == 0) {
                selected = i;
                break;
            }
        }
    }
    if (selected < 0 && md->device_paths->len > 0)
        selected = 0;
    if (selected >= 0)
        gtk_drop_down_set_selected(GTK_DROP_DOWN(md->device_dropdown), selected);

    update_key_label(md);
    update_hotkey_label(md);
    g_signal_connect(md->device_dropdown, "changed", G_CALLBACK(macro_device_changed), md);
    macro_dialog_refresh_save(md);

    g_signal_connect(md->dialog, "response", G_CALLBACK(macro_dialog_response), md);
    g_signal_connect(md->dialog, "destroy", G_CALLBACK(macro_dialog_destroy), md);

    gtk_window_present(GTK_WINDOW(md->dialog));
}

static void on_choose_key_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    MacroDialog *md = user_data;
    if (md->capture != NULL)
        return;
    start_key_capture(GTK_WINDOW(g_main_window), md);
}

static void on_set_hotkey_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    MacroDialog *md = user_data;
    guint keyval = md->keyval;
    GdkModifierType mods = md->mods;

    if (run_hotkey_capture(GTK_WINDOW(g_main_window), &keyval, &mods)) {
        md->keyval = keyval;
        md->mods = mods;
        update_hotkey_label(md);
    }
}

/* ------------------------------------------------------------------------- */
/* CLI and privilege escalation                                              */
/* ------------------------------------------------------------------------- */

static void print_help(const char *argv0)
{
    g_print("Usage: %s [OPTIONS]\n\n"
            "Create and trigger keyboard macros on Linux.\n\n"
            "Options:\n"
            "  --config PATH     Use PATH instead of the default config file.\n"
            "  --no-elevate       Do not request root privileges (device access may fail).\n"
            "  -h, --help        Show this help.\n"
            "  --version         Show the version.\n",
            argv0);
}

static void parse_options(int argc, char **argv, Options *opts)
{
    memset(opts, 0, sizeof(*opts));
    opts->config_path = NULL;
    opts->no_elevate = FALSE;
    opts->original_uid = getuid();
    opts->original_gid = getgid();

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (g_strcmp0(arg, "--config") == 0) {
            if (i + 1 >= argc) {
                g_printerr("Missing value for --config\n");
                exit(EXIT_FAILURE);
            }
            opts->config_path = g_strdup(argv[++i]);
        } else if (g_str_has_prefix(arg, "--config=")) {
            opts->config_path = g_strdup(arg + 9);
        } else if (g_strcmp0(arg, "--no-elevate") == 0) {
            opts->no_elevate = TRUE;
        } else if (g_strcmp0(arg, "--original-uid") == 0 && i + 1 < argc) {
            opts->original_uid = (uid_t)g_ascii_strtoull(argv[++i], NULL, 10);
        } else if (g_strcmp0(arg, "--original-gid") == 0 && i + 1 < argc) {
            opts->original_gid = (gid_t)g_ascii_strtoull(argv[++i], NULL, 10);
        } else if (g_strcmp0(arg, "--help") == 0 || g_strcmp0(arg, "-h") == 0) {
            print_help(argv[0]);
            exit(EXIT_SUCCESS);
        } else if (g_strcmp0(arg, "--version") == 0) {
            g_print("macro-editor %s\n", APP_VERSION);
            exit(EXIT_SUCCESS);
        } else if (arg[0] == '-') {
            g_printerr("Unknown option: %s\n", arg);
            print_help(argv[0]);
            exit(EXIT_FAILURE);
        } else {
            g_printerr("Unexpected argument: %s\n", arg);
            print_help(argv[0]);
            exit(EXIT_FAILURE);
        }
    }

    if (opts->config_path == NULL) {
        opts->config_path = default_config_path();
    } else if (!g_path_is_absolute(opts->config_path)) {
        char *absolute = g_build_filename(g_get_current_dir(), opts->config_path, NULL);
        g_free(opts->config_path);
        opts->config_path = absolute;
    }
}

static char *resolve_executable(const char *argv0)
{
    if (strchr(argv0, '/') != NULL)
        return g_strdup(argv0);

    char *in_path = g_find_program_in_path(argv0);
    return in_path != NULL ? in_path : g_strdup(argv0);
}

/*
 * Re-executes the program with elevated privileges. The --original-uid/gid
 * options let the elevated instance restore ownership of the config file.
 */
static int exec_elevated(const char *prog, char **prefix, int prefix_len,
                         const char *app, const char *config,
                         uid_t uid, gid_t gid)
{
    gchar *uid_str = g_strdup_printf("%u", (unsigned int)uid);
    gchar *gid_str = g_strdup_printf("%u", (unsigned int)gid);
    gchar **args = g_new(gchar *, (size_t)prefix_len + 8);
    for (int i = 0; i < prefix_len; i++)
        args[i] = prefix[i];
    args[prefix_len] = (gchar *)app;
    args[prefix_len + 1] = (gchar *)"--config";
    args[prefix_len + 2] = (gchar *)config;
    args[prefix_len + 3] = (gchar *)"--original-uid";
    args[prefix_len + 4] = uid_str;
    args[prefix_len + 5] = (gchar *)"--original-gid";
    args[prefix_len + 6] = gid_str;
    args[prefix_len + 7] = NULL;

    execvp(prog, args);

    int err = errno;
    g_free(uid_str);
    g_free(gid_str);
    g_free(args);
    errno = err;
    return -1;
}

static gboolean try_elevate(const Options *opts, const char *app)
{
    char *pkexec_prefix[] = { "pkexec", NULL };
    exec_elevated("pkexec", pkexec_prefix, 1, app, opts->config_path,
                 opts->original_uid, opts->original_gid);

    char *sudo_n_prefix[] = { "sudo", "-n", NULL };
    exec_elevated("sudo", sudo_n_prefix, 2, app, opts->config_path,
                 opts->original_uid, opts->original_gid);

    char *sudo_prefix[] = { "sudo", NULL };
    exec_elevated("sudo", sudo_prefix, 1, app, opts->config_path,
                 opts->original_uid, opts->original_gid);

    return FALSE;
}

/* ------------------------------------------------------------------------- */
/* Application                                                               */
/* ------------------------------------------------------------------------- */

static void update_hotkeys_header(GtkHeaderBar *header_bar, gboolean available)
{
    GtkWidget *title = gtk_label_new(APP_TITLE);
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);

    GtkWidget *subtitle = gtk_label_new(available ?
        "Global hotkeys available (X11)." :
        "Global hotkeys need X11; use the Start/Stop buttons.");
    gtk_label_set_xalign(GTK_LABEL(subtitle), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(subtitle), PANGO_ELLIPSIZE_END);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(box), title);
    gtk_box_append(GTK_BOX(box), subtitle);

    gtk_header_bar_set_title_widget(header_bar, box);
}

static void on_new_macro_clicked(GtkWidget *button, gpointer user_data)
{
    (void)button;
    show_macro_dialog(GTK_WINDOW(user_data), NULL);
}

static void on_refresh_devices_clicked(GtkWidget *button, gpointer user_data)
{
    (void)button;
    refresh_devices();
    rebuild_macro_list();
    gtk_window_present(GTK_WINDOW(user_data));
}

static void on_activate(GtkApplication *app, gpointer user_data)
{
    GtkWidget *window;
    GtkWidget *box;
    GtkWidget *scrolled;
    GtkWidget *header_bar;
    gboolean config_ok;

    (void)user_data;

    config_ok = load_config();

    g_uinput_nodes = g_hash_table_new(g_str_hash, g_str_equal);
    g_hotkeys_active = hotkeys_available();

    window = gtk_application_window_new(app);
    g_main_window = window;
    gtk_window_set_title(GTK_WINDOW(window), APP_TITLE);
    gtk_window_set_default_size(GTK_WINDOW(window), 760, 520);

    header_bar = gtk_header_bar_new();
    gtk_window_set_titlebar(GTK_WINDOW(window), GTK_WIDGET(header_bar));
    update_hotkeys_header(GTK_HEADER_BAR(header_bar), g_hotkeys_active);

    GtkWidget *new_button = gtk_button_new_with_label("New Macro");
    GtkWidget *refresh_button = gtk_button_new_with_label("Refresh Devices");
    g_signal_connect(new_button, "clicked", G_CALLBACK(on_new_macro_clicked), window);
    g_signal_connect(refresh_button, "clicked", G_CALLBACK(on_refresh_devices_clicked), window);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header_bar), refresh_button);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header_bar), new_button);

    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(GTK_WINDOW(window), box);

    scrolled = gtk_scrolled_window_new();
    gtk_widget_set_hexpand(scrolled, TRUE);
    gtk_widget_set_vexpand(scrolled, TRUE);
    gtk_box_append(GTK_BOX(box), scrolled);

    g_list_box = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(g_list_box), GTK_SELECTION_NONE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), g_list_box);
    gtk_box_append(GTK_BOX(box), g_list_box);

    g_status_label = gtk_label_new("Ready.");
    gtk_label_set_xalign(GTK_LABEL(g_status_label), 0.0f);
    gtk_widget_set_margin_start(g_status_label, 12);
    gtk_widget_set_margin_end(g_status_label, 12);
    gtk_widget_set_margin_top(g_status_label, 6);
    gtk_widget_set_margin_bottom(g_status_label, 6);
    gtk_box_append(GTK_BOX(box), g_status_label);

    if (!config_ok)
        set_status("Could not read configuration; starting with an empty list.");

    refresh_devices();
    rebuild_macro_list();

    for (int i = 0; i < g_store.count; i++) {
        if (g_store.macros[i].active)
            macro_start(&g_store.macros[i]);
    }
    rebuild_macro_list();

    if (g_hotkeys_active)
        hotkeys_start();

    gtk_window_present(GTK_WINDOW(window));
}

static void on_shutdown(GtkApplication *app, gpointer user_data)
{
    (void)app;
    (void)user_data;

    for (int i = 0; i < g_store.count; i++)
        macro_stop_thread(&g_store.macros[i]);

    hotkeys_stop();

    for (int i = 0; i < g_device_count; i++) {
        g_free(g_devices[i].path);
        g_free(g_devices[i].name);
        g_free(g_devices[i].display);
    }
    g_free(g_devices);
    g_devices = NULL;
    g_device_count = 0;

    if (g_uinput_nodes != NULL) {
        g_hash_table_unref(g_uinput_nodes);
        g_uinput_nodes = NULL;
    }

    g_mutex_clear(&g_runtime_lock);
}

int main(int argc, char *argv[])
{
    Options opts;

    parse_options(argc, argv, &opts);
    g_orig_uid = opts.original_uid;
    g_orig_gid = opts.original_gid;

    if (geteuid() != 0 && !opts.no_elevate) {
        char *executable = resolve_executable(argv[0]);
        if (!try_elevate(&opts, executable)) {
            g_printerr("Error: unable to request root privileges.\n"
                       "Use pkexec or sudo, or re-run with --no-elevate to try without root.\n");
            g_free(executable);
            return 1;
        }
        g_free(executable);
        return 0; /* Not reached if exec succeeds. */
    }

    if (geteuid() != 0)
        g_printerr("Warning: not running as root; input device access and virtual devices may fail.\n");

    g_config_path = opts.config_path;

    g_mutex_init(&g_runtime_lock);

    g_autoptr(GtkApplication) app = gtk_application_new(APP_ID, G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    g_signal_connect(app, "shutdown", G_CALLBACK(on_shutdown), NULL);

    /*
     * All options were handled above; run with a minimal argv so GApplication
     * does not treat internal flags as file arguments.
     */
    char *clean_argv[] = { argv[0], NULL };
    int status = g_application_run(G_APPLICATION(app), 1, clean_argv);

    return status;
}