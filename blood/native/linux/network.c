#include <gio/gio.h>
#include <sys/eventfd.h>
#include <unistd.h>

typedef struct {
    GSocketConnectable *address;
    GSocketConnection *socket;
    GIOStream *io;
    GError *error;
    GCancellable *cancel;
} Stream;

static void upgrade(Stream *s) {
    if (!s->io || s->error) return;
    GIOStream *tls = g_tls_client_connection_new(s->io, s->address, &s->error);
    g_object_unref(s->io);
    s->io = tls;
    if (tls) g_tls_connection_handshake(G_TLS_CONNECTION(tls), s->cancel, &s->error);
}

static void connect_stream(Stream *s, int tls) {
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_socket_client_set_timeout(client, 20);
    g_socket_client_set_enable_proxy(client, FALSE);
    s->socket = g_socket_client_connect(client, s->address, s->cancel, &s->error);
    if (!s->socket) return;
    s->io = G_IO_STREAM(g_object_ref(s->socket));
    if (tls) upgrade(s);
}

static void clear_stream(Stream *s) {
    g_clear_object(&s->io);
    g_clear_object(&s->socket);
    g_clear_object(&s->address);
    g_clear_object(&s->cancel);
    g_clear_error(&s->error);
}

static GSocketConnectable *address(const uint8_t *host, size_t n, uint16_t port) {
    g_autofree char *name = g_strndup((const char *)host, n);
    return g_network_address_new(name, port);
}

uint64_t poscar_stream_open(const uint8_t *host, size_t n, uint16_t port, int32_t tls) {
    Stream *s = g_new0(Stream, 1);
    s->address = address(host, n, port);
    connect_stream(s, tls);
    return (uintptr_t)s;
}

void poscar_stream_start_tls(uint64_t h) { upgrade((Stream *)h); }

static int status(GError *error) {
    return g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) ? -2 : -1;
}

int64_t poscar_stream_read(uint64_t h, uint8_t *out, size_t cap, uint32_t ms) {
    Stream *s = (Stream *)h;
    if (s->error) return status(s->error);
    g_socket_set_timeout(g_socket_connection_get_socket(s->socket), (ms+999)/1000);
    gssize n = g_input_stream_read(g_io_stream_get_input_stream(s->io), out, cap, NULL, &s->error);
    return n > 0 ? n : status(s->error);
}

int32_t poscar_stream_write(uint64_t h, const uint8_t *data, size_t len, uint32_t ms) {
    Stream *s = (Stream *)h;
    if (s->error) return status(s->error);
    g_socket_set_timeout(g_socket_connection_get_socket(s->socket), (ms+999)/1000);
    return g_output_stream_write_all(g_io_stream_get_output_stream(s->io), data, len, NULL, NULL, &s->error) ? 0 : status(s->error);
}

static size_t failure(GError *error, uint8_t *out, size_t cap) {
    const char *text = error ? error->message : "Connection closed";
    size_t n = MIN(strlen(text), cap);
    memcpy(out, text, n);
    return n;
}

uint64_t poscar_stream_failure(uint64_t h, uint8_t *out, size_t cap) {
    return failure(((Stream *)h)->error, out, cap);
}

void poscar_stream_close(uint64_t h) {
    clear_stream((Stream *)h);
    g_free((void *)h);
}

// IMAP IDLE waits on the same poll set as account commands. Signal decrypted
// bytes, not socket readability (a TLS record can span several reads).
typedef struct {
    Stream stream;
    int fd, state, tls;
    GMutex lock;
    GThread *thread;
    GByteArray *bytes;
    GError *failure;
} Inbox;

static void signal_fd(int fd) {
    while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
}

static void drain(int fd) {
    eventfd_t count;
    while (eventfd_read(fd, &count) < 0 && errno == EINTR) {}
}

static void transition(Inbox *box, int state, GError *error) {
    g_mutex_lock(&box->lock);
    if (box->state >= 0) {
        box->state = state;
        if (error) box->failure = g_error_copy(error);
        signal_fd(box->fd);
    }
    g_mutex_unlock(&box->lock);
}

static gpointer receive(gpointer data) {
    Inbox *box = data;
    Stream *s = &box->stream;
    connect_stream(s, box->tls);
    if (s->error) {
        transition(box, -1, s->error);
        return NULL;
    }
    g_socket_set_timeout(g_socket_connection_get_socket(s->socket), 0);
    transition(box, 1, NULL);
    uint8_t buf[32768];
    GInputStream *in = g_io_stream_get_input_stream(s->io);
    for (;;) {
        gssize n = g_input_stream_read(in, buf, sizeof buf, s->cancel, &s->error);
        if (n <= 0) break;
        g_mutex_lock(&box->lock);
        g_byte_array_append(box->bytes, buf, n);
        signal_fd(box->fd);
        g_mutex_unlock(&box->lock);
    }
    transition(box, s->error ? -1 : -2, s->error);
    return NULL;
}

uint64_t poscar_net_open(const uint8_t *host, size_t n, uint16_t port, int32_t tls) {
    Inbox *box = g_new0(Inbox, 1);
    box->fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    box->stream.address = address(host, n, port);
    box->stream.cancel = g_cancellable_new();
    box->bytes = g_byte_array_new();
    box->tls = tls;
    if (box->fd < 0) box->state = -1;
    else box->thread = g_thread_new("imap", receive, box);
    return (uintptr_t)box;
}

int32_t poscar_net_fd(uint64_t h) { return ((Inbox *)h)->fd; }

int32_t poscar_net_state(uint64_t h) {
    Inbox *box = (Inbox *)h;
    g_autoptr(GMutexLocker) lock = g_mutex_locker_new(&box->lock);
    return box->state;
}

uint64_t poscar_net_failure(uint64_t h, uint8_t *out, size_t cap) {
    Inbox *box = (Inbox *)h;
    g_autoptr(GMutexLocker) lock = g_mutex_locker_new(&box->lock);
    return failure(box->failure, out, cap);
}

void poscar_net_send(uint64_t h, const uint8_t *data, size_t n) {
    Inbox *box = (Inbox *)h;
    if (poscar_net_state(h) != 1) return;
    g_autoptr(GError) error = NULL;
    GOutputStream *out = g_io_stream_get_output_stream(box->stream.io);
    if (!g_output_stream_write_all(out, data, n, NULL, box->stream.cancel, &error))
        transition(box, -1, error);
}

uint64_t poscar_net_available(uint64_t h) {
    Inbox *box = (Inbox *)h;
    g_autoptr(GMutexLocker) lock = g_mutex_locker_new(&box->lock);
    drain(box->fd);
    return box->bytes->len;
}

uint64_t poscar_net_take(uint64_t h, uint8_t *out, size_t cap) {
    Inbox *box = (Inbox *)h;
    g_autoptr(GMutexLocker) lock = g_mutex_locker_new(&box->lock);
    size_t n = MIN(cap, box->bytes->len);
    memcpy(out, box->bytes->data, n);
    g_byte_array_remove_range(box->bytes, 0, n);
    return n;
}

void poscar_net_close(uint64_t h) {
    Inbox *box = (Inbox *)h;
    g_cancellable_cancel(box->stream.cancel);
    if (box->thread) g_thread_join(box->thread);
    clear_stream(&box->stream);
    g_clear_error(&box->failure);
    g_byte_array_unref(box->bytes);
    g_mutex_clear(&box->lock);
    close(box->fd);
    g_free(box);
}

typedef struct { GMutex lock; GQueue items; int fd; } Queue;
static Queue queues[64];

int32_t poscar_queues_start(void) {
    for (size_t i = 0; i < G_N_ELEMENTS(queues); i++) {
        queues[i].fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (queues[i].fd < 0) return 0;
    }
    return 1;
}

int32_t poscar_queue_fd(uint32_t id) { return queues[id % 64].fd; }

void poscar_queue_push(uint32_t id, int64_t item) {
    Queue *q = &queues[id % 64];
    g_autoptr(GMutexLocker) lock = g_mutex_locker_new(&q->lock);
    if (g_queue_find(&q->items, (void *)(intptr_t)item)) return;
    g_queue_push_tail(&q->items, (void *)(intptr_t)item);
    signal_fd(q->fd);
}

int32_t poscar_queue_pop(uint32_t id, int64_t *item) {
    Queue *q = &queues[id % 64];
    g_autoptr(GMutexLocker) lock = g_mutex_locker_new(&q->lock);
    if (g_queue_is_empty(&q->items)) return 0;
    *item = (intptr_t)g_queue_pop_head(&q->items);
    if (g_queue_is_empty(&q->items)) drain(q->fd);
    return 1;
}
