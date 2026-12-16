#include "x11.h"

#include <X11/Xatom.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PROPERTY_LIMIT = 1024 * 1024 };

static bool
get_bytes(X11 *x, Window window, Atom property, Atom type, unsigned char **data, unsigned long *size)
{
    Atom actual;
    int format;
    unsigned long rest;
    *data = NULL;
    *size = 0;
    int status = XGetWindowProperty(x->display, window, property, 0, PROPERTY_LIMIT / 4, False,
        type, &actual, &format, size, &rest, data);
    return status == Success && !rest && (actual == None || (actual == type && format == 8));
}

XrmDatabase
x11_resources(X11 *x)
{
    XrmInitialize();
    unsigned char *data;
    unsigned long size;
    XrmDatabase db = NULL;
    if (get_bytes(x, RootWindow(x->display, 0), XA_RESOURCE_MANAGER, XA_STRING, &data, &size) && size)
        db = XrmGetStringDatabase((char *)data);
    if (data) XFree(data);
    return db;
}

static double
resource_dpi(X11 *x)
{
    double dpi = 0;
    XrmDatabase db = x11_resources(x);
    XrmValue value;
    char *type;
    if (db && XrmGetResource(db, "Xft.dpi", "Xft.Dpi", &type, &value) && !strcmp(type, "String")) {
        char *end;
        double n = strtod(value.addr, &end);
        if (end != value.addr && !*end && isfinite(n) && n > 0) dpi = n;
    }
    if (db) XrmDestroyDatabase(db);
    return dpi;
}

static uint32_t
read_number(const unsigned char *bytes, unsigned count, bool big_endian)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < count; i++) {
        unsigned index = big_endian ? i : count - 1 - i;
        value = (value << 8) | bytes[index];
    }
    return value;
}

static size_t
padded(size_t size)
{
    return (size + 3) & ~(size_t)3;
}

static double
settings_dpi(const unsigned char *bytes, size_t size)
{
    if (size < 12 || bytes[0] > MSBFirst) return 0;
    bool big = bytes[0] == MSBFirst;
    uint32_t records = read_number(bytes + 8, 4, big);
    size_t at = 12;
    for (uint32_t i = 0; i < records && size - at >= 8; i++) {
        unsigned type = bytes[at];
        size_t length = read_number(bytes + at + 2, 2, big);
        const unsigned char *name = bytes + at + 4;
        if (padded(length) > size - at - 8) return 0;
        at += 8 + padded(length);
        if (size - at < 4) return 0;
        if (type == 0) {
            if (length == 7 && !memcmp(name, "Xft/DPI", 7)) {
                uint32_t dpi = read_number(bytes + at, 4, big);
                return dpi <= INT32_MAX ? dpi / 1024.0 : 0;
            }
            at += 4;
        } else if (type == 1) {
            size_t value = read_number(bytes + at, 4, big);
            if (value > size - at - 4 || padded(value) > size - at - 4) return 0;
            at += 4 + padded(value);
        } else if (type == 2 && size - at >= 8) {
            at += 8;
        } else return 0;
    }
    return 0;
}

double
x11_dpi(X11 *x)
{
    Window owner = XGetSelectionOwner(x->display, x->settings_selection);
    if (owner) {
        unsigned char *bytes;
        unsigned long size;
        double dpi = 0;
        if (get_bytes(x, owner, x->settings_property, x->settings_property, &bytes, &size))
            dpi = settings_dpi(bytes, size);
        if (bytes) XFree(bytes);
        if (dpi > 0) return dpi;
    }
    double dpi = resource_dpi(x);
    return dpi > 0 ? dpi : 96;
}

float
x11_ui_scale(X11 *x)
{
    return (float)fmax(.5, fmin(4, x11_dpi(x) / 96));
}

static void
put_number(unsigned char *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++) bytes[i] = (unsigned char)(value >> (8 * i));
}

static void
publish_settings(X11 *x, int dpi)
{
    unsigned char data[32] = {LSBFirst};
    uint32_t serial = ++x->settings_serial;
    put_number(data + 4, serial);
    put_number(data + 8, 1);
    data[14] = 7;
    memcpy(data + 16, "Xft/DPI", 7);
    put_number(data + 24, serial);
    put_number(data + 28, (uint32_t)dpi * 1024);
    XChangeProperty(x->display, x->settings_window, x->settings_property, x->settings_property,
        8, PropModeReplace, data, sizeof data);
    x->published_dpi = dpi;
}

static bool
start_settings(X11 *x, int dpi)
{
    Display *d = x->display;
    x->settings_window = XCreateSimpleWindow(d, x->root, 0, 0, 1, 1, 0, 0, 0);
    x->settings_serial = 0;
    XSelectInput(d, x->settings_window, PropertyChangeMask);
    publish_settings(x, dpi);
    XSync(d, False);
    XEvent event;
    if (XCheckWindowEvent(d, x->settings_window, PropertyChangeMask, &event)) {
        Time time = event.xproperty.time;
        XSetSelectionOwner(d, x->settings_selection, x->settings_window, time);
        if (XGetSelectionOwner(d, x->settings_selection) == x->settings_window) {
            XEvent manager = {.xclient = {.type = ClientMessage, .display = d, .window = x->root,
                .message_type = XInternAtom(d, "MANAGER", False), .format = 32,
                .data.l = {(long)time, (long)x->settings_selection, (long)x->settings_window}}};
            XSendEvent(d, x->root, False, StructureNotifyMask, &manager);
            return true;
        }
    }
    XDestroyWindow(d, x->settings_window);
    x->settings_window = None;
    return false;
}

/* Keep unrelated resources byte-for-byte, including continued values. */
static unsigned char *
updated_resources(X11 *x, int dpi, int *length)
{
    unsigned char *data;
    unsigned long size;
    if (!get_bytes(x, RootWindow(x->display, 0), XA_RESOURCE_MANAGER, XA_STRING, &data, &size)) {
        if (data) XFree(data);
        return NULL;
    }
    while (size && !data[size - 1]) size--;
    if (size && memchr(data, 0, size)) {
        XFree(data);
        return NULL;
    }
    unsigned char *result = malloc(size + 32);
    if (!result) {
        if (data) XFree(data);
        return NULL;
    }
    size_t written = 0;
    for (size_t start = 0, end = 0; start < size; start = end) {
        bool escaped = false;
        while (end < size) {
            unsigned char c = data[end++];
            if (c == '\n' && !escaped) break;
            escaped = c == '\\' && !escaped;
        }
        size_t key = start;
        while (key < end && (data[key] == ' ' || data[key] == '\t')) key++;
        if (end - key > 7 && !memcmp(data + key, "Xft.dpi", 7)) {
            key += 7;
            while (key < end && (data[key] == ' ' || data[key] == '\t')) key++;
            if (key < end && data[key] == ':') continue;
        }
        memcpy(result + written, data + start, end - start);
        written += end - start;
    }
    if (data) XFree(data);
    if (written && result[written - 1] != '\n') result[written++] = '\n';
    *length = (int)written + snprintf((char *)result + written, 31, "Xft.dpi:\t%d\n", dpi);
    long max_request = XExtendedMaxRequestSize(x->display);
    if (!max_request) max_request = XMaxRequestSize(x->display);
    if ((*length + 3) / 4 + 7 > max_request) {
        free(result);
        return NULL;
    }
    return result;
}

bool
x11_set_dpi(X11 *x, int dpi, char *error)
{
    if (dpi < 48 || dpi > 384) {
        snprintf(error, ERROR_SIZE, "DPI must be between 48 and 384.");
        return false;
    }
    Display *d = x->display;
    Window root = RootWindow(d, 0);
    bool ok = false;
    XGrabServer(d);
    Window owner = XGetSelectionOwner(d, x->settings_selection);
    if (owner && owner != x->settings_window) {
        snprintf(error, ERROR_SIZE, "A desktop settings manager controls scaling. Use its display settings.");
    } else {
        int length;
        unsigned char *resources = updated_resources(x, dpi, &length);
        if (!resources) {
            snprintf(error, ERROR_SIZE, "Cannot update the X11 resource database.");
        } else if (owner || start_settings(x, dpi)) {
            XChangeProperty(d, root, XA_RESOURCE_MANAGER, XA_STRING, 8, PropModeReplace, resources, length);
            if (owner) publish_settings(x, dpi);
            unsigned long value = (unsigned long)dpi;
            XChangeProperty(d, x->root, x->settings_marker, XA_CARDINAL, 32, PropModeReplace,
                (unsigned char *)&value, 1);
            ok = true;
        } else snprintf(error, ERROR_SIZE, "Cannot publish live X11 settings.");
        free(resources);
    }
    XUngrabServer(d);
    XSync(d, False);
    return ok;
}

void
x11_resume_dpi(X11 *x)
{
    XSelectInput(x->display, RootWindow(x->display, 0), PropertyChangeMask);
    Atom type;
    int format;
    unsigned long count, rest;
    unsigned char *value = NULL;
    if (XGetWindowProperty(x->display, x->root, x->settings_marker, 0, 1, False, XA_CARDINAL,
        &type, &format, &count, &rest, &value) == Success && format == 32 && count == 1 && !rest) {
        double dpi = resource_dpi(x);
        if (dpi >= 48 && dpi <= 384) {
            char error[ERROR_SIZE];
            (void)x11_set_dpi(x, (int)lround(dpi), error);
        }
    }
    if (value) XFree(value);
}

void
x11_dpi_event(X11 *x, const XEvent *event)
{
    if (!x->settings_window) return;
    if (event->type == SelectionClear && event->xselectionclear.selection == x->settings_selection &&
        event->xselectionclear.window == x->settings_window) {
        XDestroyWindow(x->display, x->settings_window);
        XDeleteProperty(x->display, x->root, x->settings_marker);
        x->settings_window = None;
        return;
    }
    if (event->type == PropertyNotify && event->xproperty.atom == XA_RESOURCE_MANAGER &&
        event->xproperty.window == RootWindow(x->display, 0)) {
        double value = resource_dpi(x);
        int dpi = value >= 48 && value <= 384 ? (int)lround(value) : 96;
        if (dpi != x->published_dpi) publish_settings(x, dpi);
    }
}
