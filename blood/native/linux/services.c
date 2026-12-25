#include <libsecret/secret.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <stdint.h>
#include <unistd.h>

static const SecretSchema schema = {
    .name = "org.poscar.Account",
    .attributes = {{"account", SECRET_SCHEMA_ATTRIBUTE_STRING}, {NULL, 0}}
};

static int unavailable(const char *message, uint8_t *out, size_t cap, uint64_t *n) {
    *n = MIN(cap, strlen(message));
    memcpy(out, message, *n);
    return 0;
}

int32_t poscar_secret(const uint8_t *account, size_t len, uint8_t *out, size_t cap, uint64_t *n) {
    g_autofree char *id = g_strndup((const char *)account, len);
    g_autoptr(GError) error = NULL;
    char *value = secret_password_lookup_sync(&schema, NULL, &error, "account", id, NULL);
    if (!value) return unavailable(error ? error->message : "No saved password", out, cap, n);
    size_t size = strlen(value);
    if (size <= cap) memcpy(out, value, size);
    secret_password_free(value);
    if (size > cap) return unavailable("Password too long", out, cap, n);
    *n = size;
    return 1;
}

int32_t poscar_secret_save(const uint8_t *account, size_t len, const uint8_t *secret, size_t size,
                           uint8_t *out, size_t cap, uint64_t *n) {
    g_autofree char *id = g_strndup((const char *)account, len);
    g_autoptr(GError) error = NULL;
    char *value = g_strndup((const char *)secret, size);
    gboolean saved = secret_password_store_sync(&schema, SECRET_COLLECTION_DEFAULT, "Poscar mail",
                                                 value, NULL, &error, "account", id, NULL);
    secret_password_free(value);
    *n = 0;
    return saved || unavailable(error ? error->message : "Unlock your keyring", out, cap, n);
}

void poscar_secret_forget(const uint8_t *account, size_t len) {
    g_autofree char *id = g_strndup((const char *)account, len);
    secret_password_clear_sync(&schema, NULL, NULL, "account", id, NULL);
}

void poscar_quit(int32_t code) { _exit(code); }

int32_t poscar_google_is_configured(void) { return 0; }
void poscar_google_cancel(void) {}
int32_t poscar_google_sign_in(const uint8_t *hint, size_t len, uint8_t *out, size_t cap, uint64_t *n) {
    return unavailable("Use a Google app password on Linux", out, cap, n);
}
int32_t poscar_google_token(const uint8_t *refresh, size_t len, uint8_t *out, size_t cap, uint64_t *n, int64_t *lifetime) {
    *lifetime = 0;
    return unavailable("Google OAuth is unavailable on Linux", out, cap, n);
}

int32_t poscar_text_decode(const uint8_t *name, size_t len, const uint8_t *data, size_t size,
                           uint8_t *out, size_t cap, uint64_t *n) {
    g_autofree char *charset = g_strndup((const char *)name, len);
    size_t bytes;
    *n = 0;
    g_autofree char *text = g_convert((const char *)data, size, "UTF-8", charset, NULL, &bytes, NULL);
    if (!text || bytes > cap) return 0;
    memcpy(out, text, bytes);
    *n = bytes;
    return 1;
}

uint64_t poscar_mime_type(const uint8_t *ext, size_t len, uint8_t *out, size_t cap) {
    g_autofree char *path = g_strdup_printf("file.%.*s", (int)len, ext);
    g_autofree char *type = g_content_type_guess(path, NULL, 0, NULL);
    g_autofree char *mime = g_content_type_get_mime_type(type);
    if (!mime || strlen(mime) > cap) return 0;
    memcpy(out, mime, strlen(mime));
    return strlen(mime);
}

static GdkPixbuf *image(const uint8_t *data, size_t len, int width, int height) {
    g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_data(data, len, NULL);
    return gdk_pixbuf_new_from_stream_at_scale(stream, width, height, TRUE, NULL, NULL);
}

uint64_t poscar_thumbnail(const uint8_t *data, size_t len, const uint8_t *mime, size_t ml,
                          const uint8_t *ext, size_t el, uint8_t *out, size_t cap) {
    if (ml < 6 || memcmp(mime, "image/", 6)) return 0;
    g_autoptr(GdkPixbuf) pix = image(data, len, 480, 480);
    g_autofree char *jpeg = NULL;
    size_t size;
    if (!pix || !gdk_pixbuf_save_to_buffer(pix, &jpeg, &size, "jpeg", NULL, NULL) || size > cap) return 0;
    memcpy(out, jpeg, size);
    return size;
}

static int pixels(GdkPixbuf *src, uint32_t w, uint32_t h, uint8_t *out, size_t cap) {
    if (!src || !w || !h || w > 16384 || h > 16384 || cap < (size_t)w*h*4) return 0;
    g_autoptr(GdkPixbuf) dest = gdk_pixbuf_new_from_data(out, GDK_COLORSPACE_RGB, TRUE, 8, w, h, w*4, NULL, NULL);
    double scale = MAX((double)w/gdk_pixbuf_get_width(src), (double)h/gdk_pixbuf_get_height(src));
    gdk_pixbuf_scale(src, dest, 0, 0, w, h, (w-scale*gdk_pixbuf_get_width(src))/2, 0, scale, scale, GDK_INTERP_BILINEAR);
    return 1;
}

int32_t poscar_thumbnail_pixels(const uint8_t *data, size_t len, uint32_t w, uint32_t h, uint8_t *out, size_t cap) {
    g_autoptr(GdkPixbuf) pix = image(data, len, 480, 480);
    return pixels(pix, w, h, out, cap);
}

int32_t poscar_resource_pixels(const uint8_t *name, size_t len, uint32_t w, uint32_t h, uint8_t *out, size_t cap) {
    g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
    if (!exe || len != 10 || memcmp(name, "Mascot.png", 10)) return 0;
    g_autofree char *dir = g_path_get_dirname(exe);
    g_autofree char *path = g_build_filename(dir, "Mascot.png", NULL);
    g_autoptr(GdkPixbuf) pix = gdk_pixbuf_new_from_file(path, NULL);
    return pixels(pix, w, h, out, cap);
}
