#ifndef UNDOCKED_X11_H
#define UNDOCKED_X11_H

#include "undocked.h"
#include <X11/Xlib.h>
#include <X11/Xresource.h>
#include <X11/extensions/Xrandr.h>

typedef struct {
    Display *display;
    int screen, event;
    Window root;
    Atom settings_selection, settings_property, settings_marker;
    Window settings_window;
    uint32_t settings_serial;
    int published_dpi;
} X11;

bool x11_open(X11 *, char *);
Backend x11_backend(X11 *);
bool x11_change(X11 *, XEvent *);
void x11_class(X11 *, Window, const char *, const char *);
unsigned long x11_color(Visual *, unsigned, unsigned, unsigned);
XrmDatabase x11_resources(X11 *);
double x11_dpi(X11 *);
float x11_ui_scale(X11 *);
bool x11_set_dpi(X11 *, int, char *);
void x11_resume_dpi(X11 *);
void x11_dpi_event(X11 *, const XEvent *);

#endif
