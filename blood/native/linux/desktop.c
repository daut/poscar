#include <webkit2/webkit2.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <stdint.h>

typedef const uint8_t *Bytes;
static char *text(Bytes data, size_t n) {
    return n ? g_strndup((const char *)data, n) : g_strdup("");
}

static GQueue events;
static int timer;
static GtkWidget *reader;
static WebKitWebView *page;
static char *password;
static GHashTable *drafts;

static void post(const char *format, ...) {
    va_list args;
    va_start(args, format);
    g_queue_push_tail(&events, g_strdup_vprintf(format, args));
    va_end(args);
}

// Drive GTK on Blood's window thread. Only tick while a native surface is open.
static void tick(gboolean active) {
    struct itimerspec interval = {0};
    if (active) interval.it_value.tv_nsec = interval.it_interval.tv_nsec = 16666667;
    timerfd_settime(timer, 0, &interval, NULL);
}

int32_t poscar_web_start(int32_t timing) {
    gtk_init(NULL, NULL);
    drafts = g_hash_table_new(g_direct_hash, g_direct_equal);
    timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    return timer;
}

uint64_t poscar_web_event(uint8_t *out, size_t cap) {
    uint64_t ticks;
    if (read(timer, &ticks, sizeof ticks) > 0) {
        for (int i = 0; i < 64 && g_main_context_iteration(NULL, FALSE); i++) {}
    }
    g_autofree char *event = g_queue_pop_head(&events);
    if (!event || strlen(event) > cap) {
        if (!password && !g_hash_table_size(drafts) && (!reader || !gtk_widget_get_visible(reader))) tick(FALSE);
        return 0;
    }
    memcpy(out, event, strlen(event));
    return strlen(event);
}

static void run_js(WebKitWebView *view, const char *script) {
    if (view) webkit_web_view_evaluate_javascript(view, script, -1, NULL, NULL, NULL, NULL, NULL);
}

static void loaded(WebKitWebView *view, WebKitLoadEvent event, gpointer data) {
    if (event != WEBKIT_LOAD_FINISHED) return;
    run_js(view, "document.querySelectorAll('iframe.body').forEach(f=>{"
        "const d=f.contentDocument;if(!d?.body)return;"
        "new ResizeObserver(()=>{f.style.height=Math.ceil(d.body.getBoundingClientRect().height)+'px'}).observe(d.body)})");
}

static gboolean navigate(WebKitWebView *view, WebKitPolicyDecision *decision, WebKitPolicyDecisionType type, gpointer data) {
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) return FALSE;
    WebKitNavigationAction *action = webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
    const char *uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
    if (g_str_equal(uri, "about:blank") || g_str_equal(uri, "about:srcdoc")) return FALSE;
    webkit_policy_decision_ignore(decision);
    if (!webkit_navigation_action_is_user_gesture(action)) return TRUE;
    if (g_str_has_prefix(uri, "https://") || g_str_has_prefix(uri, "http://"))
        g_app_info_launch_default_for_uri(uri, NULL, NULL);
    else if (view == page) {
        // Never forward arbitrary poscar:// commands from mail to the app.
        unsigned long long id, index;
        if (sscanf(uri, "poscar://toggle/%llu", &id) == 1) {
            g_autofree char *js = g_strdup_printf("document.getElementById('m%llu')?.classList.toggle('open')", id);
            run_js(view, js);
        } else if (sscanf(uri, "poscar://quotes/%llu", &id) == 1) {
            g_autofree char *js = g_strdup_printf("document.getElementById('f%llu')?.contentDocument?.documentElement.classList.toggle('show-quotes')", id);
            run_js(view, js);
        } else if (g_str_equal(uri, "poscar://load-images") || g_str_equal(uri, "poscar://load-images/"))
            post("poscar://load-images");
        else if (sscanf(uri, "poscar://attachment/%llu/%llu", &id, &index) == 2)
            post("poscar://attachment/%llu/%llu", id, index);
        else if (sscanf(uri, "poscar://save-attachment/%llu/%llu", &id, &index) == 2)
            post("poscar://save-attachment/%llu/%llu", id, index);
    }
    return TRUE;
}

static WebKitWebView *web_view(void) {
    WebKitWebView *view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "is-ephemeral", TRUE, NULL));
    webkit_settings_set_enable_javascript_markup(webkit_web_view_get_settings(view), FALSE);
    g_signal_connect(view, "decide-policy", G_CALLBACK(navigate), NULL);
    g_signal_connect(view, "load-changed", G_CALLBACK(loaded), NULL);
    return view;
}

static gboolean back(GtkWidget *window, GdkEvent *event, gpointer data) {
    post("poscar://app/back");
    return TRUE;
}

static gboolean reader_key(GtkWidget *window, GdkEventKey *event, gpointer data) {
    if (event->keyval == GDK_KEY_Escape) return back(window, NULL, NULL);
    if (event->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK)) return FALSE;
    gunichar key = gdk_keyval_to_unicode(event->keyval);
    if (key <= ' ' || key > 126 || key == '/') return FALSE;
    post("poscar://app/key/%c", key);
    return TRUE;
}

// Cache source rather than starting a WebKit process for each preloaded thread.
static struct { uint64_t key; char *html; } pages[3];
static unsigned next;

int32_t poscar_web_has(uint64_t key) {
    for (int i = 0; i < 3; i++) if (pages[i].html && pages[i].key == key) return 1;
    return 0;
}

void poscar_web_prepare(uint64_t key, Bytes html, size_t len) {
    g_free(pages[next].html);
    pages[next].html = text(html, len);
    pages[next].key = key;
    next = (next+1)%3;
}

int32_t poscar_web_show(uint64_t key) {
    if (!drafts) return 0;
    if (!reader) {
        reader = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_window_set_title(GTK_WINDOW(reader), "Pošćar — Conversation");
        gtk_window_set_default_size(GTK_WINDOW(reader), 760, 800);
        g_signal_connect(reader, "delete-event", G_CALLBACK(back), NULL);
        g_signal_connect(reader, "key-press-event", G_CALLBACK(reader_key), NULL);
        page = web_view();
        gtk_container_add(GTK_CONTAINER(reader), GTK_WIDGET(page));
    }
    for (int i = 0; i < 3; i++) {
        if (!pages[i].html || pages[i].key != key) continue;
        webkit_web_view_load_html(page, pages[i].html, NULL);
        gtk_widget_show_all(reader);
        tick(TRUE);
        return 1;
    }
    return 0;
}

void poscar_web_hide(void) {
    if (!drafts) return;
    if (reader) gtk_widget_hide(reader);
    tick(g_hash_table_size(drafts) > 0);
}

void poscar_web_scroll(float pages) {
    char amount[G_ASCII_DTOSTR_BUF_SIZE];
    g_autofree char *js = g_strdup_printf("window.scrollBy(0,innerHeight*%s)", g_ascii_dtostr(amount, sizeof amount, pages));
    run_js(page, js);
}

void poscar_web_focus(uint32_t id) {
    g_autofree char *js = g_strdup_printf("(()=>{const m=document.getElementById('m%u');m?.classList.add('open');m?.scrollIntoView()})()", id);
    run_js(page, js);
}

int32_t poscar_open_file(Bytes path, size_t len, int32_t reveal) {
    g_autofree char *file = text(path, len);
    g_autofree char *dir = g_path_get_dirname(file);
    g_autofree char *uri = g_filename_to_uri(reveal ? dir : file, NULL, NULL);
    return uri && g_app_info_launch_default_for_uri(uri, NULL, NULL);
}

int32_t poscar_is_dark(void) {
    gboolean dark = FALSE;
    g_autofree char *theme = NULL;
    g_object_get(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", &dark, "gtk-theme-name", &theme, NULL);
    return dark || (theme && strstr(theme, "dark"));
}

void poscar_system_ask_password(Bytes title, size_t tl, Bytes help, size_t hl) {
    if (!drafts) return; // The headless rehearsal supplies its own password.
    GtkWidget *dialog = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_CANCEL, "%.*s", (int)tl, title);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%.*s", (int)hl, help);
    gtk_dialog_add_button(GTK_DIALOG(dialog), "Sign In", GTK_RESPONSE_OK);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_OK);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), entry);
    gtk_widget_show_all(dialog);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        password = g_strdup(gtk_entry_get_text(GTK_ENTRY(entry)));
        post("poscar://app/password");
    }
    gtk_widget_destroy(dialog);
    if (password) tick(TRUE);
}

uint64_t poscar_system_take_password(uint8_t *out, size_t cap) {
    if (!password) return 0;
    size_t n = strlen(password);
    if (n <= cap) memcpy(out, password, n);
    explicit_bzero(password, n);
    g_clear_pointer(&password, g_free);
    tick(g_hash_table_size(drafts) || (reader && gtk_widget_get_visible(reader)));
    return n <= cap ? n : 0;
}

static gboolean ask(Bytes question, size_t ql, Bytes detail, size_t dl, Bytes button, size_t bl) {
    GtkWidget *dialog = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_CANCEL, "%.*s", (int)ql, question);
    if (dl) gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%.*s", (int)dl, detail);
    g_autofree char *label = text(button, bl);
    gtk_dialog_add_button(GTK_DIALOG(dialog), label, GTK_RESPONSE_OK);
    int result = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    return result == GTK_RESPONSE_OK;
}

void poscar_system_ask(Bytes q, size_t ql, Bytes detail, size_t dl, Bytes b, size_t bl, Bytes answer, size_t al) {
    if (ask(q, ql, detail, dl, b, bl)) post("poscar://app/%.*s", (int)al, answer);
    tick(TRUE);
}

void poscar_system_colors(uint32_t rgb, int32_t on) {
    if (!on) return;
    GtkWidget *dialog = gtk_color_chooser_dialog_new("Choose a color", NULL);
    GdkRGBA color = {(rgb>>16)/255., ((rgb>>8)&255)/255., (rgb&255)/255., 1};
    gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(dialog), &color);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(dialog), &color);
        post("poscar://app/color/%02x%02x%02x", (int)(color.red*255), (int)(color.green*255), (int)(color.blue*255));
    }
    gtk_widget_destroy(dialog);
    tick(TRUE);
}

void poscar_system_notify(int64_t message, Bytes title, size_t tl, Bytes subtitle, size_t sl, Bytes body, size_t bl) {
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return;
    g_autofree char *heading = text(title, tl);
    g_autofree char *content = g_markup_printf_escaped("%.*s\n%.*s", (int)sl, subtitle, (int)bl, body);
    g_dbus_connection_call(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications", "Notify", g_variant_new("(susssasa{sv}i)", "Poscar", 0u, "mail-unread",
        heading, content, NULL, NULL, -1), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

typedef struct {
    uint32_t id;
    GtkWidget *window, *stack, *editor;
    WebKitWebView *preview;
    GByteArray *files;
} Draft;

static Draft *draft(uint32_t id) { return g_hash_table_lookup(drafts, GUINT_TO_POINTER(id)); }
static GHashTable *shortcuts;

void poscar_compose_set_keys(Bytes keys, size_t len) {
    if (shortcuts) g_hash_table_unref(shortcuts);
    shortcuts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_autofree char *bindings = text(keys, len);
    g_auto(GStrv) lines = g_strsplit(bindings, "\n", -1);
    for (char **line = lines; *line; line++) {
        char *space = strchr(*line, ' ');
        if (!space) continue;
        *space = 0;
        g_hash_table_insert(shortcuts, g_strdup(*line), g_strdup(space+1));
    }
}

static gboolean close_draft(GtkWidget *window, GdkEvent *event, Draft *d) {
    post("poscar://compose/%u/close", d->id);
    return TRUE;
}

static gboolean draft_key(GtkWidget *window, GdkEventKey *event, Draft *d) {
    if (event->keyval == GDK_KEY_Escape) return close_draft(window, NULL, d);
    if (!d->id || !(event->state & GDK_CONTROL_MASK)) return FALSE;
    const char *key = event->keyval == GDK_KEY_Return ? "enter" : gdk_keyval_name(gdk_keyval_to_lower(event->keyval));
    g_autofree char *chord = g_strdup_printf("%s%scmd+%s", event->state & GDK_MOD1_MASK ? "opt+" : "",
                                             event->state & GDK_SHIFT_MASK ? "shift+" : "", key);
    const char *order = g_hash_table_lookup(shortcuts, chord);
    if (!order) return FALSE;
    post("poscar://compose/%u/%s", d->id, order);
    return TRUE;
}

void poscar_compose_set_text(uint32_t id, Bytes value, size_t n) {
    Draft *d = draft(id);
    if (d) gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(d->editor)), n ? (const char *)value : "", n);
}

int32_t poscar_compose_attach(uint32_t id, Bytes title, size_t tl, Bytes body, size_t bl) {
    Draft *d = g_new0(Draft, 1);
    d->id = id;
    d->files = g_byte_array_new();
    d->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    g_autofree char *name = g_strdup_printf("Pošćar — %s", id ? "Message body" : "Signature");
    gtk_window_set_title(GTK_WINDOW(d->window), name);
    gtk_window_set_default_size(GTK_WINDOW(d->window), 620, 440);
    g_signal_connect(d->window, "delete-event", G_CALLBACK(close_draft), d);
    g_signal_connect(d->window, "key-press-event", G_CALLBACK(draft_key), d);
    d->stack = gtk_stack_new();
    gtk_container_add(GTK_CONTAINER(d->window), d->stack);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    d->editor = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(d->editor), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(d->editor), 16);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(d->editor), 16);
    gtk_container_add(GTK_CONTAINER(scroll), d->editor);
    gtk_stack_add_named(GTK_STACK(d->stack), scroll, "editor");
    g_hash_table_insert(drafts, GUINT_TO_POINTER(id), d);
    poscar_compose_set_text(id, body, bl);
    tick(TRUE);
    return 1;
}

void poscar_compose_detach(uint32_t id) {
    Draft *d = draft(id);
    if (!d) return;
    gtk_widget_destroy(d->window);
    g_hash_table_remove(drafts, GUINT_TO_POINTER(id));
    g_byte_array_unref(d->files);
    g_free(d);
}

void poscar_compose_place(uint32_t id, float x, float y, float w, float h, int32_t preview) {
    Draft *d = draft(id);
    if (!d) return;
    gtk_widget_show_all(d->window);
    gtk_stack_set_visible_child_name(GTK_STACK(d->stack), preview && d->preview ? "preview" : "editor");
}

void poscar_compose_hide(uint32_t id) {
    if (draft(id)) gtk_widget_hide(draft(id)->window);
}

void poscar_compose_focus(uint32_t id, int32_t in_text) {
    Draft *d = draft(id);
    if (!d || !in_text) return;
    gtk_window_present(GTK_WINDOW(d->window));
    gtk_widget_grab_focus(d->editor);
}

static char *body(uint32_t id) {
    Draft *d = draft(id);
    if (!d) return g_strdup("");
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(d->editor));
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(buffer, &start, &end);
    return gtk_text_buffer_get_text(buffer, &start, &end, TRUE);
}

uint64_t poscar_compose_size(uint32_t id) {
    g_autofree char *value = body(id);
    return strlen(value);
}

uint64_t poscar_compose_copy(uint32_t id, uint8_t *out, size_t cap) {
    g_autofree char *value = body(id);
    size_t n = MIN(strlen(value), cap);
    if (n) memcpy(out, value, n);
    return n;
}

void poscar_compose_preview(uint32_t id, Bytes html, size_t len) {
    Draft *d = draft(id);
    if (!d) return;
    if (!d->preview) {
        d->preview = web_view();
        gtk_stack_add_named(GTK_STACK(d->stack), GTK_WIDGET(d->preview), "preview");
    }
    g_autofree char *source = text(html, len);
    webkit_web_view_load_html(d->preview, source, NULL);
}

void poscar_compose_choose_files(uint32_t id) {
    Draft *d = draft(id);
    if (!d) return;
    GtkWidget *dialog = gtk_file_chooser_dialog_new("Attach files", GTK_WINDOW(d->window),
        GTK_FILE_CHOOSER_ACTION_OPEN, "Cancel", GTK_RESPONSE_CANCEL, "Attach", GTK_RESPONSE_OK, NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dialog), TRUE);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        GSList *files = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(dialog));
        g_byte_array_set_size(d->files, 0);
        for (GSList *f = files; f; f = f->next)
            g_byte_array_append(d->files, f->data, strlen(f->data)+1);
        g_slist_free_full(files, g_free);
        post("poscar://compose/%u/chosen", id);
    }
    gtk_widget_destroy(dialog);
}

uint64_t poscar_compose_chosen(uint32_t id, uint8_t *out, size_t cap) {
    Draft *d = draft(id);
    if (!d || d->files->len > cap) return 0;
    memcpy(out, d->files->data, d->files->len);
    return d->files->len;
}

void poscar_compose_ask(uint32_t id, Bytes q, size_t ql, Bytes b, size_t bl, Bytes answer, size_t al) {
    if (ask(q, ql, NULL, 0, b, bl)) post("poscar://compose/%u/%.*s", id, (int)al, answer);
    else post("poscar://compose/%u/keep", id);
}

void poscar_compose_ask_time(uint32_t id) {
    GtkWidget *dialog = gtk_dialog_new_with_buttons("Send later", NULL, GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, "Schedule", GTK_RESPONSE_OK, NULL);
    GtkWidget *calendar = gtk_calendar_new();
    GtkWidget *hour = gtk_spin_button_new_with_range(0, 23, 1);
    GtkWidget *minute = gtk_spin_button_new_with_range(0, 59, 1);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_add(GTK_CONTAINER(box), calendar);
    gtk_container_add(GTK_CONTAINER(box), gtk_label_new("Local hour (0–23) and minute"));
    gtk_container_add(GTK_CONTAINER(box), hour);
    gtk_container_add(GTK_CONTAINER(box), minute);
    gtk_widget_show_all(dialog);
    while (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        guint y, m, day;
        gtk_calendar_get_date(GTK_CALENDAR(calendar), &y, &m, &day);
        g_autoptr(GDateTime) time = g_date_time_new_local(y, m+1, day, gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(hour)),
                                                          gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(minute)), 0);
        if (time && g_date_time_to_unix(time) > g_get_real_time()/G_USEC_PER_SEC) {
            post("poscar://compose/%u/at-%" G_GINT64_FORMAT, id, g_date_time_to_unix(time)*1000);
            break;
        }
        gtk_window_set_title(GTK_WINDOW(dialog), "Choose a future time");
    }
    gtk_widget_destroy(dialog);
}

// Separate GTK windows are positioned by the compositor, not the Blood canvas.
void poscar_compose_snippet(uint32_t id, uint32_t which, Bytes html, size_t len) {}
void poscar_compose_place_snippet(uint32_t id, uint32_t which, float x, float y, float w, float h) {}
void poscar_web_place(float x, float y, float w, float h) {}
void poscar_web_cover(float x, float y, float w, float h, float radius, int32_t modal) {}
void poscar_title_button(float from, float to) {}
void poscar_record_keys(int32_t on) {}
void poscar_set_typing(int32_t on) {}
int32_t poscar_web_warm(void) { return 0; }
int32_t poscar_system_start(void) { return 1; }
int32_t poscar_system_is_release(void) { return 0; }
int32_t poscar_system_notifications_allowed(void) { return 1; }
int32_t poscar_system_hot_key(Bytes key, size_t len) { return len == 0; }
uint64_t poscar_system_swift_setting(Bytes key, size_t len, uint8_t *out, size_t cap) { return 0; }
void poscar_system_menu_bar(int32_t on) {}
void poscar_system_dock(int32_t on) {}
void poscar_system_notification_settings(void) {}
void poscar_system_front(void) {}
void poscar_system_unread(uint32_t unread) {}
