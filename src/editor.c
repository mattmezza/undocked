#include "painter.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum Page { DISPLAYS, PRESETS_PAGE, ARRANGE, DISPLAY_MODES, SCALING };
enum PresetDialog { NO_DIALOG, NEW_PRESET, PRESET_ACTIONS, RENAME_PRESET, OVERWRITE_PRESET,
                    DELETE_PRESET, PRESET_INFO };

typedef struct {
    X11 x;
    Window window;
    Atom close, protocols, wake;
    Cursor cursor[CUI_CURSOR_GRABBING + 1];
    cui_cursor last_cursor;
    GC gc;
    Painter paint;
    Config config;
    Reply live;
    Layout base, draft, extended;
    bool editing, closing, mirrored, save_auto, have_extended, redraw;
    bool focus_name, select_name, save_enter, pointer_down, drag_moved, frame_ready, drawer_animating;
    long long drawer_opened;
    size_t caret;
    int selected, dragging, from_x, from_y, offset, menu_count, active_count;
    float scale, origin_x, origin_y, start_x, start_y, dpi_scale, ui_scale;
    double dpi;
    cui_rect tiles[OUTPUTS], canvas;
    enum Page page;
    enum PresetDialog dialog;
    char name[NAME], notice[ERROR_SIZE], form_error[ERROR_SIZE];
    char preset_target[NAME];
    char presets[PRESETS][NAME];
    bool active[PRESETS];
} Editor;

static int
ui_width(const Editor *e)
{
    return (int)lroundf(e->paint.width / e->ui_scale);
}

static int
ui_height(const Editor *e)
{
    return (int)lroundf(e->paint.height / e->ui_scale);
}

static cui_color
mix(cui_color a, cui_color b, float amount)
{
    return cui_color_mix_oklab(a, b, amount);
}

static void
fill(Editor *e, cui_rect bounds, cui_color color, float radius)
{
    cui_context *ui = e->paint.ui;
    cui_begin_absolute_box(ui, 0, (cui_box){.background = color, .radius = radius}, bounds);
    cui_end_box(ui);
}

static void
label(Editor *e, cui_rect bounds, const char *text, float size, cui_color color, bool mono, bool center)
{
    if (bounds.w <= 0 || bounds.h <= 0) return;
    cui_context *ui = e->paint.ui;
    cui_begin_absolute_box(ui, 0, (cui_box){
        .align_x = center ? CUI_ALIGN_CENTER : CUI_ALIGN_START, .align_y = CUI_ALIGN_CENTER}, bounds);
    cui_text_style style = {.monospace = mono,
        .weight = !mono && size >= 18 ? CUI_TEXT_WEIGHT_MEDIUM : CUI_TEXT_WEIGHT_NORMAL};
    cui_str visible = cui_string(text);
    while (visible.length && cui_measure_text_ex(ui, visible, size, style).width > bounds.w) {
        visible.length--;
        while (visible.length && ((unsigned char)visible.data[visible.length] & 0xc0) == 0x80)
            visible.length--;
    }
    cui_text_line(ui, visible, size, color, size + 4, style);
    cui_end_box(ui);
}

static void
paragraph(Editor *e, cui_rect bounds, const char *text, float size, cui_color color)
{
    if (!*text) return;
    cui_context *ui = e->paint.ui;
    cui_text_style style = {0};
    float line = size + 5;
    cui_begin_absolute_box(ui, 0, (cui_box){.clip = true}, bounds);
    for (float y = 0; *text && y + line <= bounds.h; y += line) {
        const char *hard_end = text + strcspn(text, "\n");
        const char *end = hard_end;
        while (end > text && cui_measure_text_ex(ui, (cui_str){text, (size_t)(end - text)}, size,
                                                  style).width > bounds.w) {
            const char *space = end;
            while (space > text && space[-1] != ' ') space--;
            if (space > text) end = space - 1;
            else {
                do end--; while (end > text && ((unsigned char)*end & 0xc0) == 0x80);
            }
        }
        if (end == text && end != hard_end) break;
        cui_begin_absolute_box(ui, 0, (cui_box){0}, (cui_rect){0, y, bounds.w, line});
        cui_text_line(ui, (cui_str){text, (size_t)(end - text)}, size, color, line, style);
        cui_end_box(ui);
        text = end;
        while (*text == ' ') text++;
        if (*text == '\n') text++;
    }
    cui_end_box(ui);
}

enum ButtonStyle { QUIET, SELECTED, PRIMARY, DESTRUCTIVE };

static bool
button(Editor *e, const char *key, cui_rect bounds, const char *name, enum Icon icon,
       enum ButtonStyle style, bool disabled, bool mono, bool icon_only)
{
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    cui_id id = cui_id_from(ui, key);
    cui_interaction last = cui_interaction_state(ui, id);
    cui_color bg = {0}, border = {0}, fg = t.foreground;
    if (style == SELECTED) { bg = mix(t.background, t.accent, .12f); fg = t.accent; }
    if (style == PRIMARY) { bg = t.accent; fg = t.on_accent; }
    if (style == DESTRUCTIVE) { bg = mix(t.panel, t.warning, .15f); fg = t.warning; }
    if (disabled) {
        bg = (cui_color){0};
        fg = mix(t.panel, t.muted, .65f);
    } else if (last.pressed || last.hovered) {
        if (!bg.a) bg = t.panel;
        bg = mix(bg, style == PRIMARY ? t.foreground : t.accent, last.pressed ? .23f : .1f);
    }
    if (last.focus_visible && !disabled)
        border = style == PRIMARY ? t.on_accent : (style == DESTRUCTIVE ? t.warning : t.accent);
    cui_begin_absolute_box(ui, id, (cui_box){
        .background = bg, .border = border, .border_width = border.a ? 1 : 0,
        .radius = t.radius, .align_x = CUI_ALIGN_CENTER, .align_y = CUI_ALIGN_CENTER
    }, bounds);
    cui_interaction state = cui_interact(ui, id, CUI_ROLE_BUTTON, cui_string(name), disabled,
                                         style == SELECTED, 0);
    if (!disabled) cui_set_cursor(ui, id, CUI_CURSOR_POINTER);
    cui_begin_box(ui, 0, (cui_box){.row = true, .gap = 7, .align_y = CUI_ALIGN_CENTER});
    paint_icon(ui, icon, 16, fg);
    if (!icon_only)
        cui_text_line(ui, cui_string(name), 14, fg, 18, (cui_text_style){
            .monospace = mono, .weight = mono ? CUI_TEXT_WEIGHT_NORMAL : CUI_TEXT_WEIGHT_MEDIUM});
    cui_end_box(ui);
    cui_end_box(ui);
    if (state.activated) e->redraw = true;
    return state.activated;
}

static void
icon_at(Editor *e, enum Icon icon, float x, float y, float size, cui_color color)
{
    cui_context *ui = e->paint.ui;
    cui_begin_absolute_box(ui, 0, (cui_box){0}, (cui_rect){x, y, size, size});
    paint_icon(ui, icon, size, color);
    cui_end_box(ui);
}

static const Placement *
main_display(const Layout *layout)
{
    const Placement *first = NULL;
    for (int i = 0; i < layout->count; i++) {
        const Placement *p = &layout->output[i];
        if (!p->enabled) continue;
        if (p->primary) return p;
        if (!first) first = p;
    }
    return first;
}

static bool
resolve_preset(const Editor *e, const Preset *preset, Layout *layout, char *error)
{
    return resolve_layout(&e->live.topology, &preset->layout, e->config.match_ports, layout, error) &&
           normalize_layout(&e->live.topology, layout, error);
}

static bool
refresh_presets(Editor *e)
{
    char names[PRESETS][NAME], path[PATH_SIZE], error[ERROR_SIZE];
    int count = preset_list(&e->config, names);
    bool changed = count != e->menu_count;
    Layout current = e->base;
    bool confirmed = !e->live.remaining && normalize_layout(&e->live.topology, &current, error);
    e->active_count = 0;
    for (int i = 0; i < count; i++) {
        Preset preset;
        Layout saved;
        bool active = confirmed && preset_path(&e->config, names[i], path, error) &&
            preset_read(path, &preset, error) && resolve_preset(e, &preset, &saved, error) &&
            layout_equal(&current, &saved);
        changed |= e->active[i] != active || strcmp(e->presets[i], names[i]) != 0;
        e->active_count += active;
        e->active[i] = active;
        strcpy(e->presets[i], names[i]);
    }
    e->menu_count = count;
    return changed;
}

static cui_rect
window_area(const Editor *e, int x, int y)
{
    cui_rect area = {0, 0, e->live.topology.width, e->live.topology.height};
    const Placement *primary = main_display(&e->base);
    if (primary) {
        int w, h;
        dimensions(*primary, &w, &h);
        area = (cui_rect){primary->x, primary->y, w, h};
    }
    float best = 0;
    for (int i = 0; i < e->base.count; i++) {
        Placement p = e->base.output[i];
        if (!p.enabled) continue;
        int w, h;
        dimensions(p, &w, &h);
        float overlap = fmaxf(0, fminf(x + e->paint.width, p.x + w) - fmaxf(x, p.x)) *
                        fmaxf(0, fminf(y + e->paint.height, p.y + h) - fmaxf(y, p.y));
        if (overlap > best) {
            area = (cui_rect){p.x, p.y, w, h};
            best = overlap;
        }
    }
    area.w = fmaxf(1, area.w);
    area.h = fmaxf(1, area.h);
    return area;
}

static float
fit_scale(const Editor *e, cui_rect area)
{
    return fminf(e->dpi_scale, fminf(area.w / 640, area.h / 480));
}

static int
fit_size(int logical, float scale, float limit)
{
    return (int)fmaxf(1, fminf(roundf(logical * scale), fminf(limit, 4096)));
}

static void
window_hints(Editor *e, int width, int height)
{
    XSizeHints hints = {.flags = PMinSize | PMaxSize,
        .min_width = fit_size(640, e->ui_scale, width),
        .min_height = fit_size(480, e->ui_scale, height),
        .max_width = fit_size(1920, e->ui_scale, 4096),
        .max_height = fit_size(1440, e->ui_scale, 4096)};
    XSetWMNormalHints(e->x.display, e->window, &hints);
}

static void
keep_visible(Editor *e)
{
    if (!e->window) return;
    Display *d = e->x.display;
    int x, y;
    Window child;
    if (!XTranslateCoordinates(d, e->window, e->x.root, 0, 0, &x, &y, &child)) return;
    cui_rect area = window_area(e, x, y);
    float scale = fit_scale(e, area);
    int width = (int)fminf(e->paint.width, area.w), height = (int)fminf(e->paint.height, area.h);
    if (scale != e->ui_scale) {
        width = fit_size(ui_width(e), scale, area.w);
        height = fit_size(ui_height(e), scale, area.h);
        e->ui_scale = scale;
        e->dragging = -1;
        e->pointer_down = false;
        cui_queue_event(e->paint.ui, (cui_event){.type = CUI_EVENT_CANCEL});
        window_hints(e, width, height);
    }
    if (x < area.x || x + width > area.x + area.w || y < area.y || y + height > area.y + area.h) {
        window_hints(e, width, height);
        XMoveResizeWindow(d, e->window, (int)(area.x + (area.w - width) / 2),
            (int)(area.y + (area.h - height) / 2), (unsigned)width, (unsigned)height);
    } else if (width != e->paint.width || height != e->paint.height) {
        XResizeWindow(d, e->window, (unsigned)width, (unsigned)height);
    }
}

static bool
refresh_dpi(Editor *e)
{
    double dpi = x11_dpi(&e->x);
    if (dpi == e->dpi) return false;
    e->dpi = dpi;
    e->dpi_scale = (float)fmax(.5, fmin(4, dpi / 96));
    keep_visible(e);
    return true;
}

static void
receive(Editor *e, Reply reply, bool reset)
{
    uint64_t old = topology_key(&e->live.topology);
    uint64_t next = topology_key(&reply.topology);
    bool changed = e->live.version && old != next;
    bool confirmation_changed = (e->live.remaining > 0) != (reply.remaining > 0);
    Layout active = current_layout(&reply.topology);
    bool moved = !layout_equal(&active, &e->base);
    e->live = reply;
    e->base = active;
    if (reply.remaining || changed) e->dialog = NO_DIALOG;
    if (moved && e->frame_ready) keep_visible(e);
    if (reset || changed || confirmation_changed || (!e->editing && moved && e->dragging < 0)) {
        e->draft = e->base;
        e->editing = false;
        e->dragging = -1;
        e->mirrored = layout_mirrored(&e->draft);
        if (changed) {
            e->have_extended = false;
            e->selected = -1;
            if (e->page == DISPLAY_MODES) e->page = DISPLAYS;
            strcpy(e->notice, "Connected displays changed. Layout refreshed.");
        }
        if (e->selected >= e->draft.count) e->selected = -1;
    }
}

static bool
ask(Editor *e, enum Command action, const Layout *layout)
{
    Request request = {.version = REQUEST_VERSION, .command = (uint32_t)action};
    if (layout) {
        request.expected = topology_key(&e->live.topology);
        request.flags = STRICT_PORTS;
        request.layout = *layout;
    }
    Reply reply;
    if (!rpc(&request, &reply, true)) {
        snprintf(e->notice, sizeof e->notice, "%s", reply.message);
        return false;
    }
    receive(e, reply, action == APPLY || action == KEEP || action == REVERT);
    if (action != GET) *e->notice = 0;
    if (action == APPLY || action == KEEP || action == REVERT)
        e->redraw |= refresh_presets(e);
    return true;
}

static void
edit(Editor *e)
{
    e->editing = !layout_equal(&e->base, &e->draft);
    e->mirrored = layout_mirrored(&e->draft);
    *e->notice = 0;
}

static void
use_suggestion(Editor *e, const char *kind)
{
    Layout next = e->draft;
    if (!suggest(&e->live.topology, &next, kind, e->notice)) return;
    e->draft = next;
    edit(e);
}

static void
set_mirror(Editor *e, bool mirror)
{
    if (mirror == e->mirrored) return;
    if (mirror) {
        e->extended = e->draft;
        e->have_extended = true;
        use_suggestion(e, "mirror");
    } else if (e->have_extended) {
        e->draft = e->extended;
        edit(e);
    } else if (extend_layout(&e->live, &e->draft, e->notice)) edit(e);
}

static bool
inside(cui_rect r, float x, float y)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void
projection(Editor *e, cui_rect frame)
{
    if (e->dragging >= 0) return;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (int i = 0; i < e->draft.count; i++) {
        Placement p = e->draft.output[i];
        if (!p.enabled) continue;
        int w, h;
        dimensions(p, &w, &h);
        if (p.x < x0) x0 = p.x;
        if (p.y < y0) y0 = p.y;
        if (p.x + w > x1) x1 = p.x + w;
        if (p.y + h > y1) y1 = p.y + h;
    }
    e->scale = fminf(fmaxf(16, frame.w - 48) / fmaxf(x1 - x0, 1),
                     fmaxf(16, frame.h - 48) / fmaxf(y1 - y0, 1));
    if (e->scale > 1.0f) e->scale = 1.0f;
    e->origin_x = frame.x + (frame.w - (x1 + x0) * e->scale) / 2;
    e->origin_y = frame.y + (frame.h - (y1 + y0) * e->scale) / 2;
}

static void
tile(Editor *e, int n, cui_rect r, bool disabled)
{
    const Placement *p = &e->draft.output[n];
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    char id[PORT + 16], number[12];
    snprintf(id, sizeof id, "display-%s", p->port);
    snprintf(number, sizeof number, "%d", n + 1);
    cui_id element = cui_id_from(ui, id);
    cui_color background = mix(t.panel, t.accent, n == e->selected ? .19f : .07f);
    if (!p->enabled) background = t.panel;
    cui_interaction last = cui_interaction_state(ui, element);
    cui_begin_absolute_box(ui, element, (cui_box){.background = background,
        .border = t.accent, .border_width = n == e->selected || last.focus_visible ? 1 : 0,
        .radius = t.radius}, r);
    cui_interaction clicked = cui_interact(ui, element, CUI_ROLE_BUTTON, cui_string(p->port),
                                          disabled, n == e->selected, 0);
    if (!disabled)
        cui_set_cursor(ui, element, p->enabled && !e->mirrored ? CUI_CURSOR_GRAB : CUI_CURSOR_POINTER);
    if (clicked.activated && !e->drag_moved) {
        if (e->selected < 0) e->drawer_opened = now_ms();
        e->selected = n;
        e->redraw = true;
    }
    if (!p->enabled) {
        char port[PORT + 16];
        snprintf(port, sizeof port, "%s  %s", number, p->port);
        label(e, (cui_rect){6, 0, r.w - 12, r.h}, port, 12, t.muted, true, true);
    } else {
        label(e, (cui_rect){4, 0, r.w - 8, r.h > 60 ? r.h - 21 : r.h}, number,
              floorf(fminf(48, fminf(r.h * .52f, r.w * .38f))), t.foreground, true, true);
        if (r.h > 60)
            label(e, (cui_rect){6, r.h * .5f + 16, r.w - 12, 19}, p->port, 13, t.muted, true, true);
        if (p->primary && r.w > 83 && r.h > 75)
            label(e, (cui_rect){10, 6, 67, 17}, "Primary", 11, t.accent, false, false);
    }
    cui_end_box(ui);
}

static void
draw_canvas(Editor *e, cui_rect frame, bool disabled)
{
    e->canvas = frame;
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    cui_begin_absolute_box(ui, cui_id_from(ui, "canvas"), (cui_box){0}, frame);
    cui_color dot = mix(t.background, t.border, .42f);
    int step = 20 + (int)fmaxf(frame.w, frame.h) / 120;
    for (int y = 16; y < frame.h - 11; y += step)
        for (int x = 16; x < frame.w - 11; x += step)
            fill(e, (cui_rect){(float)x, (float)y, 1, 1}, dot, 0);

    int inactive = 0;
    for (int i = 0; i < e->draft.count; i++) if (!e->draft.output[i].enabled) inactive++;
    int grid_columns = (int)((frame.w - 20) / 111);
    if (grid_columns < 1) grid_columns = 1;
    int rows = (inactive + grid_columns - 1) / grid_columns;
    cui_rect area = frame;
    int row_height = (int)fminf(34, frame.h / fmaxf(1, 2 * rows));
    area.h -= (float)rows * row_height;
    projection(e, area);
    for (int i = 0, off = 0; i < e->draft.count; i++) {
        Placement p = e->draft.output[i];
        int w, h;
        dimensions(p, &w, &h);
        if (!p.enabled) {
            e->tiles[i] = (cui_rect){frame.x + 12 + 111 * (off % grid_columns),
                frame.y + frame.h - row_height * (rows - off / grid_columns), 104, row_height - 5};
            off++;
        } else {
            float shift = e->mirrored ? (float)i * 9 : 0;
            e->tiles[i] = (cui_rect){e->origin_x + p.x * e->scale + shift,
                e->origin_y + p.y * e->scale + shift, fmaxf(16, w * e->scale), fmaxf(16, h * e->scale)};
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < e->draft.count; i++) {
            if ((i == e->selected) != (pass == 1)) continue;
            cui_rect r = e->tiles[i];
            float right = fminf(r.x + r.w - 1, frame.x + frame.w - 2);
            float bottom = fminf(r.y + r.h - 1, frame.y + frame.h - 2);
            r.x = fmaxf(r.x + 1, frame.x + 2);
            r.y = fmaxf(r.y + 1, frame.y + 2);
            r.w = right - r.x;
            r.h = bottom - r.y;
            if (r.w < 12 || r.h < 12) continue;
            r.x -= frame.x;
            r.y -= frame.y;
            tile(e, i, r, disabled);
        }
    }
    if (!e->draft.count)
        label(e, (cui_rect){10, 10, frame.w - 20, frame.h - 20}, "No displays connected", 16, t.muted, false, true);
    cui_end_box(ui);
}

static void
mode_text(char *text, size_t size, const Output *output, Mode mode)
{
    if (mode.millihz)
        snprintf(text, size, "%d×%d · %g Hz", mode.width, mode.height,
                 display_rate(output, mode) / 1000.0);
    else snprintf(text, size, "%d×%d", mode.width, mode.height);
}

static bool
checkbox(Editor *e, const char *key, cui_rect bounds, const char *name,
         bool checked, bool disabled)
{
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    cui_id id = cui_id_from(ui, key);
    cui_interaction last = cui_interaction_state(ui, id);
    cui_color ink = disabled ? t.muted : t.foreground;
    cui_begin_absolute_box(ui, id, (cui_box){
        .background = !disabled && (last.hovered || last.focus_visible) ? t.panel : (cui_color){0},
        .radius = t.radius
    }, bounds);
    cui_interaction state = cui_interact(ui, id, CUI_ROLE_CHECKBOX, cui_string(name), disabled, checked, 0);
    if (!disabled) cui_set_cursor(ui, id, CUI_CURSOR_POINTER);
    float y = floorf((bounds.h - 16) / 2);
    cui_color mark = checked ? t.accent : mix(t.border, t.muted, .4f);
    if (disabled) mark = t.border;
    fill(e, (cui_rect){6, y, 16, 16}, mark, fminf(t.radius, 3));
    if (checked) icon_at(e, ICON_CHECK, 8, y + 2, 12, disabled ? t.muted : t.on_accent);
    else fill(e, (cui_rect){7, y + 1, 14, 14}, t.background, fminf(t.radius, 2));
    label(e, (cui_rect){30, 0, bounds.w - 30, bounds.h}, name, 14, ink, false, false);
    cui_end_box(ui);
    if (state.activated) e->redraw = true;
    return state.activated;
}

static bool
action_row(Editor *e, const char *key, cui_rect bounds, const char *name, enum Icon icon,
           enum Icon trail, bool selected, bool disabled, bool mono)
{
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    cui_id id = cui_id_from(ui, key);
    cui_interaction last = cui_interaction_state(ui, id);
    cui_color ink = disabled ? t.muted : (selected ? t.accent : t.foreground);
    cui_begin_absolute_box(ui, id, (cui_box){
        .background = selected || (!disabled && (last.hovered || last.focus_visible)) ?
            mix(t.background, t.accent, selected ? .13f : .08f) : (cui_color){0},
        .radius = t.radius,
        .border = t.accent, .border_width = !disabled && last.focus_visible ? 1 : 0
    }, bounds);
    cui_interaction state = cui_interact(ui, id, CUI_ROLE_BUTTON, cui_string(name), disabled, selected, 0);
    if (!disabled) cui_set_cursor(ui, id, CUI_CURSOR_POINTER);
    float x = 10, y = floorf((bounds.h - 16) / 2);
    if (icon != ICON_NONE) {
        icon_at(e, icon, x, y, 16, ink);
        x += 26;
    }
    label(e, (cui_rect){x, 0, bounds.w - x - (trail == ICON_NONE ? 10 : 33), bounds.h},
          name, mono ? 13 : 14, ink, mono, false);
    if (trail != ICON_NONE) icon_at(e, trail, bounds.w - 25, y, 16, ink);
    cui_end_box(ui);
    if (state.activated) e->redraw = true;
    return state.activated;
}

static void
page_control(Editor *e, float right, float y, int count, int rows)
{
    int last = count > rows ? count - rows : 0;
    if (e->offset > last) e->offset = last;
    if (!last) return;
    if (button(e, "prev", (cui_rect){right - 65, y, 29, 28}, "Previous page",
               ICON_UP, QUIET, !e->offset, false, true))
        e->offset = e->offset > rows ? e->offset - rows : 0;
    if (button(e, "next", (cui_rect){right - 29, y, 29, 28}, "Next page",
               ICON_DOWN, QUIET, e->offset >= last, false, true))
        e->offset = e->offset + rows < last ? e->offset + rows : last;
}

static void
open_page(Editor *e, enum Page page)
{
    e->page = page;
    e->offset = 0;
    e->dialog = NO_DIALOG;
    *e->notice = 0;
    if (page == PRESETS_PAGE) refresh_presets(e);
}

static float
drawer_width(const Editor *e)
{
    return e->selected >= 0 ? fminf(250, ui_width(e) * .45f) : 0;
}

static void
draw_details(Editor *e, cui_rect frame, bool disabled)
{
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    cui_begin_absolute_box(ui, cui_id_from(ui, "details"), (cui_box){
        .background = mix(t.background, t.panel, .76f)}, frame);
    int selected = e->selected;
    Placement *p = &e->draft.output[selected];
    const Output *output = &e->live.topology.output[selected];
    const char *alias = alias_for(&e->config, p->port);
    char connector[PORT + 16], text[64];
    float w = frame.w - 36;
    snprintf(connector, sizeof connector, "%d  %s", selected + 1, p->port);
    label(e, (cui_rect){18, 19, w - 30, 30}, connector, 13, t.accent, true, false);
    if (button(e, "details-close", (cui_rect){frame.w - 45, 19, 27, 30}, "Close display details",
               ICON_CLOSE, QUIET, false, false, true)) e->selected = -1;
    label(e, (cui_rect){18, 52, w, 34}, *alias ? alias : output->model, 21, t.foreground, false, false);
    int active = 0;
    for (int i = 0; i < e->draft.count; i++) active += e->draft.output[i].enabled;
    if (checkbox(e, "power", (cui_rect){12, 95, w + 6, 31}, "Enabled", p->enabled,
                 disabled || (p->enabled && active <= 1) || !output->count) &&
        layout_enable(&e->live.topology, &e->draft, selected, !p->enabled)) edit(e);
    if (p->enabled) {
        label(e, (cui_rect){18, 148, w, 19}, "Resolution and refresh rate", 12, t.muted, true, false);
        mode_text(text, sizeof text, output, p->mode);
        if (action_row(e, "mode", (cui_rect){8, 169, w + 10, 32}, text,
                       ICON_NONE, ICON_FORWARD, false, disabled, true)) {
            open_page(e, DISPLAY_MODES);
            for (int i = 0; i < output->count; i++)
                if (same_mode(output->modes[i], p->mode)) { e->offset = i; break; }
        }
        label(e, (cui_rect){18, 211, 82, 31}, "Rotation", 14, t.muted, false, false);
        snprintf(text, sizeof text, "%d°", p->rotation);
        if (button(e, "rotate", (cui_rect){frame.w - 100, 211, 83, 31}, text, ICON_RESET,
                   QUIET, disabled || output->rotations == 1, true, false)) {
            do p->rotation = (p->rotation + 90) % 360;
            while (!(output->rotations & (1 << (p->rotation / 90))));
            edit(e);
        }
        if (checkbox(e, "primary", (cui_rect){12, 253, w + 6, 31}, "Primary display", p->primary,
                     disabled || p->primary)) {
            for (int i = 0; i < e->draft.count; i++) e->draft.output[i].primary = i == selected;
            edit(e);
        }
    }
    cui_end_box(ui);
}

static void
subpage_title(Editor *e, const char *title, bool disabled)
{
    if (button(e, "back", (cui_rect){23, 19, 32, 32}, "Back to displays", ICON_BACK,
               QUIET, disabled, false, true)) open_page(e, DISPLAYS);
    label(e, (cui_rect){66, 13, ui_width(e) - 230, 43}, title, 26,
          e->paint.theme.foreground, false, false);
}

static void
draw_scaling(Editor *e, bool blocked)
{
    static const int values[] = {100, 125, 150, 175, 200};
    float width = ui_width(e) - 48;
    Theme t = e->paint.theme;
    subpage_title(e, "Display scaling", blocked);
    label(e, (cui_rect){24, 65, width, 23}, "Applies to all displays in this X11 session.",
        14, t.foreground, false, false);
    label(e, (cui_rect){24, 90, width, 23}, "Some apps pick up the change when reopened.",
        13, t.muted, false, false);
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        char id[32], title[16];
        int dpi = values[i] * 96 / 100;
        bool active = dpi == e->dpi;
        snprintf(id, sizeof id, "scale-%d", values[i]);
        snprintf(title, sizeof title, "%d%%", values[i]);
        if (!action_row(e, id, (cui_rect){24, 126 + 45 * (float)i, fminf(width, 340), 40},
            title, ICON_NONE, active ? ICON_CHECK : ICON_NONE, active, blocked, false))
            continue;
        Request request = {.version = REQUEST_VERSION, .command = SET_DPI, .dpi = (uint32_t)dpi};
        Reply reply;
        if (rpc(&request, &reply, true)) *e->notice = 0;
        else snprintf(e->notice, sizeof e->notice, "%s", reply.message);
        e->redraw = true;
    }
}

static void
draw_modes(Editor *e, bool blocked)
{
    Theme t = e->paint.theme;
    float w = ui_width(e), h = ui_height(e);
    const Output *output = &e->live.topology.output[e->selected];
    Placement *p = &e->draft.output[e->selected];
    subpage_title(e, "Display mode", blocked);
    label(e, (cui_rect){26, 63, w - 52, 22}, "Resolution and refresh rate", 13, t.muted, true, false);
    label(e, (cui_rect){w - 146, 63, 120, 22}, p->port, 13, t.accent, true, false);
    int rows = (int)fmaxf(1, floorf((h - 151) / 33));
    int last = output->count > rows ? output->count - rows : 0;
    if (e->offset > last) e->offset = last;
    for (int j = 0; j < rows && j + e->offset < output->count; j++) {
        int i = j + e->offset;
        char id[28], text[80];
        Mode mode = output->modes[i];
        mode_text(text, sizeof text, output, mode);
        if (i == output->preferred) strcat(text, "  ·  Preferred");
        snprintf(id, sizeof id, "mode-%d", i);
        bool selected = same_mode(mode, p->mode);
        if (action_row(e, id, (cui_rect){23, 91 + j * 33, w - 46, 31}, text, ICON_NONE,
                       selected ? ICON_CHECK : ICON_NONE, selected, blocked, true)) {
            p->mode = mode;
            open_page(e, DISPLAYS);
            edit(e);
        }
    }
    page_control(e, w - 24, h - 48, output->count, rows);
}

static const struct {
    const char *name, *alignment;
    enum Icon icon;
} arrangements[ARRANGEMENT_COUNT] = {
    [ROW_TOP] = {"Row top", "Top", ICON_ROW},
    [ROW_CENTER] = {"Row", "Middle", ICON_ROW},
    [ROW_BOTTOM] = {"Row bottom", "Bottom", ICON_ROW},
    [COLUMN_LEFT] = {"Column left", "Left", ICON_COLUMN},
    [COLUMN_CENTER] = {"Column", "Center", ICON_COLUMN},
    [COLUMN_RIGHT] = {"Column right", "Right", ICON_COLUMN},
    [TWO_ABOVE] = {"Two above", NULL, ICON_TWO_ABOVE},
    [MIRROR] = {"Mirror", NULL, ICON_MIRROR},
    [EXTEND] = {"Extend", NULL, ICON_MONITOR}
};

static bool
show_arrangement(const Editor *e, enum Arrangement arrangement)
{
    int usable = 0;
    for (int i = 0; i < e->live.topology.count; i++) usable += e->live.topology.output[i].count > 0;
    if (usable < 2) return false;
    if (arrangement == TWO_ABOVE) return usable == 3;
    if (arrangement == MIRROR) return !e->mirrored;
    if (arrangement == EXTEND) return e->mirrored;
    return true;
}

static void
choose_arrangement(Editor *e, enum Arrangement arrangement)
{
    if (arrangement == MIRROR || arrangement == EXTEND) set_mirror(e, arrangement == MIRROR);
    else use_suggestion(e, arrangement_key(arrangement));
}

static void
draw_shortcuts(Editor *e, float w, float y)
{
    const Config *config = &e->config;
    const float left = 24, scale_width = 115, right = w - 24 - scale_width - 8, more_width = 76;
    char scale_label[40];
    snprintf(scale_label, sizeof scale_label, "Scale %.0f%%", e->dpi / 96 * 100);
    if (button(e, "display-scaling", (cui_rect){w - 24 - scale_width, y, scale_width, 33}, scale_label,
        ICON_NONE, QUIET, false, false, false)) open_page(e, SCALING);
    float x = left;
    if (button(e, "identify", (cui_rect){x, y, 84, 33}, "Identify", ICON_EYE,
               QUIET, !main_display(&e->base), false, false)) ask(e, IDENTIFY, NULL);
    if (!show_arrangement(e, ROW_CENTER)) return;
    x += 94;
    for (int i = 0; i < config->quick_count; i++) {
        enum Arrangement kind = config->quick[i];
        if (!show_arrangement(e, kind)) continue;
        float width = ceilf(cui_measure_text_ex(e->paint.ui, cui_string(arrangements[kind].name), 14,
            (cui_text_style){.weight = CUI_TEXT_WEIGHT_MEDIUM}).width) + 37;
        if (x + width + 3 > right - more_width) continue;
        if (button(e, arrangement_key(kind), (cui_rect){x, y, width, 33}, arrangements[kind].name,
                   arrangements[kind].icon, QUIET, false, false, false)) choose_arrangement(e, kind);
        x += width + 3;
    }
    if (button(e, "arrange", (cui_rect){fminf(x, right - more_width), y, more_width, 33},
               "More…", ICON_MORE, QUIET, false, false, false)) open_page(e, ARRANGE);
}

static void
draw_arrangements(Editor *e, bool blocked)
{
    static const char *const groups[] = {"Row alignment", "Column alignment", "Other layouts"};
    Theme t = e->paint.theme;
    float y = 72, width = fminf(155, (ui_width(e) - 65) / 3.0f);
    subpage_title(e, "More arrangements", blocked);
    for (int group = 0; group < 3; group++) {
        int column = 0;
        for (enum Arrangement kind = group * 3, end = (group + 1) * 3; kind < end; kind++) {
            if (!show_arrangement(e, kind)) continue;
            if (!column) label(e, (cui_rect){26, y, 200, 22}, groups[group], 13, t.muted, false, false);
            const char *name = arrangements[kind].alignment ? arrangements[kind].alignment : arrangements[kind].name;
            if (action_row(e, arrangement_key(kind), (cui_rect){23 + column * (width + 8), y + 27, width, 39},
                           name, arrangements[kind].icon, ICON_NONE, false, blocked, false)) {
                open_page(e, DISPLAYS);
                choose_arrangement(e, kind);
                return;
            }
            column++;
        }
        if (column) y += 90;
    }
}

static bool
can_save(const Editor *e)
{
    return !e->live.remaining && !e->editing && main_display(&e->base);
}

static void
open_preset_dialog(Editor *e, enum PresetDialog dialog)
{
    e->dialog = dialog;
    *e->form_error = 0;
    e->focus_name = dialog == NEW_PRESET || dialog == RENAME_PRESET;
    e->select_name = dialog == RENAME_PRESET;
    if (dialog == RENAME_PRESET) {
        strcpy(e->name, e->preset_target);
        e->caret = strlen(e->name);
    } else if (dialog == NEW_PRESET) {
        *e->name = 0;
        e->caret = 0;
        e->save_auto = false;
    }
    e->redraw = true;
}

static void
save_preset_dialog(Editor *e)
{
    enum PresetDialog action = e->dialog;
    const char *name = e->preset_target, *result;
    bool ok;
    if (action == NEW_PRESET || action == OVERWRITE_PRESET) {
        if (!ask(e, GET, NULL)) {
            strcpy(e->form_error, e->notice);
            return;
        }
        if (e->dialog != action) return;
        if (!can_save(e)) {
            strcpy(e->form_error, "Apply and keep the display layout first.");
            return;
        }
        Preset preset = {.automatic = e->save_auto, .layout = e->base};
        if (!normalize_layout(&e->live.topology, &preset.layout, e->form_error)) return;
        if (action == NEW_PRESET) {
            name = e->name;
            strcpy(preset.name, name);
            ok = preset_write(&e->config, &preset, false, e->form_error);
        } else ok = preset_overwrite(&e->config, name, &preset.layout, e->form_error);
        result = action == NEW_PRESET ? "Saved" : "Updated";
    } else if (action == RENAME_PRESET) {
        name = e->name;
        ok = preset_rename(&e->config, e->preset_target, name, e->form_error);
        result = "Renamed to";
    } else if (action == DELETE_PRESET) {
        ok = preset_delete(&e->config, name, e->form_error);
        result = "Deleted";
    } else return;
    if (!ok) return;
    e->dialog = NO_DIALOG;
    refresh_presets(e);
    snprintf(e->notice, sizeof e->notice, "%s %.63s.", result, name);
}

static bool
begin_dialog(Editor *e, const char *key, const char *title, cui_rect bounds)
{
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    fill(e, (cui_rect){0, 0, ui_width(e), ui_height(e)}, (cui_color){0, 0, 0, 155}, 0);
    if (!cui_begin_focus_scope(ui, cui_id_from(ui, "dialog-scope"), true)) return false;
    cui_id id = cui_id_from(ui, key);
    cui_begin_absolute_box(ui, id, (cui_box){.background = t.panel, .radius = t.radius}, bounds);
    cui_interact(ui, id, CUI_ROLE_DIALOG, cui_string(title), false, false, 0);
    cui_drop_shadow shadow = {.offset_y = 8, .sigma = 14, .color = {0, 0, 0, 152}};
    cui_set_drop_shadows(ui, &shadow, 1, (cui_corner_radii){t.radius, t.radius, t.radius, t.radius});
    label(e, (cui_rect){20, 12, bounds.w - 40, 32}, title, 22, t.foreground, false, false);
    return true;
}

static void
draw_preset_form(Editor *e, float width, float height)
{
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    bool rename = e->dialog == RENAME_PRESET;
    float w = fminf(376, width - 32), message_y = rename ? 118 : 148;
    float h = message_y + 66 + (*e->form_error ? 18 : 0);
    if (!begin_dialog(e, "preset-dialog", rename ? "Rename preset" : "New preset",
        (cui_rect){floorf((width - w) / 2), floorf((height - h) / 2), w, h})) return;
    label(e, (cui_rect){20, 50, w - 40, 21}, "Name", 13, t.muted, false, false);

    cui_id input = cui_id_from(ui, "preset-name");
    bool focused = e->focus_name || cui_focused(ui) == input;
    cui_begin_absolute_box(ui, input, (cui_box){.background = t.background, .radius = t.radius,
        .border = focused ? t.accent : t.border, .border_width = 1}, (cui_rect){20, 75, w - 40, 37});
    cui_interact(ui, input, CUI_ROLE_TEXTBOX, cui_string("Preset name"), false, false, 0);
    cui_set_cursor(ui, input, CUI_CURSOR_TEXT);
    cui_set_semantic_text_value_v1(ui, input, cui_string(e->name));
    if (e->focus_name) {
        cui_focus(ui, input);
        e->focus_name = false;
    }
    cui_text_style regular = {0};
    size_t start = 0;
    cui_str visible = {e->name, e->caret};
    while (!e->select_name && start < e->caret && cui_measure_text_ex(ui, visible, 15, regular).width > w - 63) {
        start++;
        visible = (cui_str){e->name + start, e->caret - start};
    }
    float caret_x = cui_measure_text_ex(ui, visible, 15, regular).width;
    if (focused && e->select_name)
        fill(e, (cui_rect){8, 8, fminf(w - 56, caret_x + 4), 21}, mix(t.background, t.accent, .4f), 2);
    label(e, (cui_rect){*e->name || !focused ? 10 : 13, 0, w - 60, 37},
          *e->name ? e->name + start : "e.g. home-dock", 15, *e->name ? t.foreground : t.muted, false, false);
    if (focused && !e->select_name) fill(e, (cui_rect){10 + floorf(caret_x), 10, 1, 17}, t.accent, 0);
    cui_end_box(ui);

    if (!rename && checkbox(e, "form-auto", (cui_rect){14, 117, w - 34, 31}, "Autoapply on connection",
                 e->save_auto, false)) e->save_auto = !e->save_auto;
    paragraph(e, (cui_rect){20, message_y, w - 40, 34}, e->form_error, 12, t.warning);
    if (button(e, "form-close", (cui_rect){w - 188, h - 49, 72, 33}, "Cancel",
               ICON_NONE, QUIET, false, false, false)) e->dialog = NO_DIALOG;
    if (button(e, "form-save", (cui_rect){w - 109, h - 49, 89, 33}, rename ? "Rename" : "Save",
               ICON_NONE, PRIMARY, !*e->name, false, false)) save_preset_dialog(e);
    cui_end_box(ui);
    cui_end_focus_scope(ui);
}

static void
draw_preset_message(Editor *e, float width, float height)
{
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    bool info = e->dialog == PRESET_INFO, deleting = e->dialog == DELETE_PRESET;
    const char *title = info ? "Preset can’t be loaded" : (deleting ? "Delete preset?" : "Overwrite preset?");
    const char *copy = info ? e->form_error : (deleting ?
        "This removes the preset script from disk." :
        "Replace this preset with the active display layout and keep its Autoapply setting.");
    float w = fminf(430, width - 32), h = info ? 189 : 208 + (*e->form_error ? 18 : 0);
    if (!begin_dialog(e, "preset-message", title,
        (cui_rect){floorf((width - w) / 2), floorf((height - h) / 2), w, h})) return;
    label(e, (cui_rect){20, 47, w - 40, 24}, e->preset_target, 14, t.accent, false, false);
    paragraph(e, (cui_rect){20, 81, w - 40, 57}, copy, 14, t.foreground);
    if (info) {
        if (button(e, "info-close", (cui_rect){w - 98, h - 48, 78, 32}, "Done",
                   ICON_NONE, PRIMARY, false, false, false)) e->dialog = NO_DIALOG;
    } else {
        paragraph(e, (cui_rect){20, 134, w - 40, 34}, e->form_error, 12, t.warning);
        if (button(e, "message-close", (cui_rect){w - 208, h - 49, 72, 33}, "Cancel",
                   ICON_NONE, QUIET, false, false, false)) e->dialog = NO_DIALOG;
        if (button(e, "message-confirm", (cui_rect){w - 126, h - 49, 106, 33},
                   deleting ? "Delete" : "Overwrite", ICON_NONE, deleting ? DESTRUCTIVE : PRIMARY,
                   false, false, false))
            save_preset_dialog(e);
    }
    cui_end_box(ui);
    cui_end_focus_scope(ui);
}

static void
draw_preset_actions(Editor *e, float width, float height)
{
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    float w = fminf(380, width - 32), h = 224;
    if (!begin_dialog(e, "preset-actions", "Preset actions",
        (cui_rect){floorf((width - w) / 2), floorf((height - h) / 2), w, h})) return;
    if (button(e, "actions-close", (cui_rect){w - 49, 12, 30, 32}, "Close preset actions",
               ICON_CLOSE, QUIET, false, false, true)) e->dialog = NO_DIALOG;
    label(e, (cui_rect){20, 47, w - 40, 24}, e->preset_target, 14, t.accent, false, false);
    if (action_row(e, "actions-rename", (cui_rect){10, 80, w - 20, 36}, "Rename",
                   ICON_NONE, ICON_FORWARD, false, false, false)) open_preset_dialog(e, RENAME_PRESET);
    if (action_row(e, "actions-overwrite", (cui_rect){10, 119, w - 20, 36}, "Overwrite with current layout",
                   ICON_NONE, ICON_FORWARD, false, !can_save(e), false)) open_preset_dialog(e, OVERWRITE_PRESET);
    if (action_row(e, "actions-delete", (cui_rect){10, 158, w - 20, 36}, "Delete",
                   ICON_NONE, ICON_FORWARD, false, false, false)) open_preset_dialog(e, DELETE_PRESET);
    if (!can_save(e))
        label(e, (cui_rect){20, 195, w - 40, 19}, "Apply and keep the display layout to overwrite.", 12, t.muted, false, false);
    cui_end_box(ui);
    cui_end_focus_scope(ui);
}

static void
draw_presets(Editor *e, bool blocked)
{
    Theme t = e->paint.theme;
    float w = ui_width(e), h = ui_height(e);
    subpage_title(e, "Manage presets", blocked);
    if (button(e, "new-preset", (cui_rect){w - 145, 19, 121, 32}, "New preset", ICON_PLUS,
               PRIMARY, blocked || !can_save(e), false, false)) open_preset_dialog(e, NEW_PRESET);
    if (!e->menu_count)
        label(e, (cui_rect){26, 77, w - 52, 26}, "No saved presets yet.", 15, t.muted, false, false);
    int rows = (int)fmaxf(1, floorf((h - 119) / 58));
    int last = e->menu_count > rows ? e->menu_count - rows : 0;
    if (e->offset > last) e->offset = last;
    for (int row = 0; row < rows && row + e->offset < e->menu_count; row++) {
        int i = row + e->offset;
        float y = 66 + row * 58;
        char path[PATH_SIZE], error[ERROR_SIZE], id[NAME + 8];
        Preset preset;
        Layout layout;
        bool found = preset_path(&e->config, e->presets[i], path, error);
        bool read = found && preset_read(path, &preset, error);
        bool match = read && resolve_preset(e, &preset, &layout, error);
        bool active = match && e->active[i];
        float name_width = w - (active ? 369 : 297);
        if (row) fill(e, (cui_rect){25, y, w - 50, 1}, mix(t.background, t.border, .47f), 0);
        label(e, (cui_rect){26, y + 3, name_width, 27}, e->presets[i], 17, t.foreground, false, false);
        if (active && name_width > 0) {
            float text_width = cui_measure_text_ex(e->paint.ui, cui_string(e->presets[i]), 17,
                (cui_text_style){0}).width;
            float x = 39 + fminf(name_width, ceilf(text_width));
            icon_at(e, ICON_CHECK, x, y + 11, 12, t.accent);
            label(e, (cui_rect){x + 17, y + 3, 48, 27}, "Active", 12, t.accent, false, false);
        }
        if (found) {
            const char *home = getenv("HOME");
            size_t len = home ? strlen(home) : 0;
            if (len && !strncmp(path, home, len) && path[len] == '/') {
                memmove(path + 1, path + len, strlen(path + len) + 1);
                path[0] = '~';
            }
            label(e, (cui_rect){26, y + 31, w - 289, 19}, path, 12, t.muted, true, false);
        }
        snprintf(id, sizeof id, "auto-%s", e->presets[i]);
        if (checkbox(e, id, (cui_rect){w - 263, y + 13, 105, 31}, "Autoapply",
                     read && preset.automatic, blocked || !read)) {
            if (preset_set_automatic(&e->config, e->presets[i], !preset.automatic, e->notice)) *e->notice = 0;
        }
        if (match) {
            snprintf(id, sizeof id, "load-%s", e->presets[i]);
            if (action_row(e, id, (cui_rect){w - 143, y + 13, 79, 31}, "Load", ICON_NONE,
                           ICON_FORWARD, false, blocked, false)) {
                e->draft = active ? e->base : layout;
                open_page(e, DISPLAYS);
                edit(e);
            }
        } else {
            snprintf(id, sizeof id, "info-%s", e->presets[i]);
            if (button(e, id, (cui_rect){w - 123, y + 13, 39, 31}, "Why can’t I load this preset?",
                       ICON_INFO, QUIET, blocked, false, true)) {
                open_preset_dialog(e, PRESET_INFO);
                strcpy(e->preset_target, e->presets[i]);
                strcpy(e->form_error, error);
            }
        }
        snprintf(id, sizeof id, "more-%s", e->presets[i]);
        char actions[NAME + 16];
        snprintf(actions, sizeof actions, "Actions for %s", e->presets[i]);
        if (button(e, id, (cui_rect){w - 64, y + 13, 40, 31}, actions,
                   ICON_MORE, QUIET, blocked || !read, false, true)) {
            strcpy(e->preset_target, e->presets[i]);
            open_preset_dialog(e, PRESET_ACTIONS);
        }
    }
    page_control(e, w - 24, h - 48, e->menu_count, rows);
}

static void
draw_displays(Editor *e, bool blocked)
{
    Theme t = e->paint.theme;
    float side = drawer_width(e), w = ui_width(e) - side, h = ui_height(e);
    char nav[NAME + 24] = "Manage presets";
    if (e->active_count == 1) {
        for (int i = 0; i < e->menu_count; i++) {
            if (!e->active[i]) continue;
            snprintf(nav, sizeof nav, "Active preset · %s", e->presets[i]);
            break;
        }
    } else if (e->active_count > 1) {
        snprintf(nav, sizeof nav, "%d matching presets", e->active_count);
    }
    float nav_width = cui_measure_text_ex(e->paint.ui, cui_string(nav), 14, (cui_text_style){0}).width + 55;
    nav_width = fminf(nav_width, fmaxf(152, w * .58f));
    icon_at(e, ICON_MONITOR, 24, 23, 23, t.foreground);
    label(e, (cui_rect){55, 13, w - nav_width - 85, 43}, "Displays", 27, t.foreground, false, false);
    if (action_row(e, "nav-presets", (cui_rect){w - 24 - nav_width, 19, nav_width, 32}, nav, ICON_NONE,
                   ICON_FORWARD, e->active_count > 0, blocked, false)) open_page(e, PRESETS_PAGE);
    draw_canvas(e, (cui_rect){24, 63, w - 48, h - 145}, blocked);

    if (!blocked) {
        draw_shortcuts(e, w, h - (e->editing ? 86 : 53));
        if (e->editing) {
            if (button(e, "reset", (cui_rect){w - 182, h - 53, 66, 33}, "Reset", ICON_NONE,
                       QUIET, false, false, false)) {
                e->draft = e->base;
                edit(e);
            }
            if (button(e, "apply", (cui_rect){w - 104, h - 53, 80, 33}, "Apply", ICON_NONE,
                       PRIMARY, false, false, false)) ask(e, APPLY, &e->draft);
        }
    }
    if (side && e->selected >= 0) {
        cui_context *ui = e->paint.ui;
        float progress = 1;
        if (e->config.drawer_ms && !cui_reduced_motion(ui))
            progress = fminf(1, (now_ms() - e->drawer_opened) / (float)e->config.drawer_ms);
        e->drawer_animating = progress < 1;
        float remaining = 1 - progress;
        cui_begin_absolute_box(ui, 0, (cui_box){.clip = true}, (cui_rect){w, 0, side, h});
        draw_details(e, (cui_rect){roundf(side * remaining * remaining * remaining), 0, side, h}, blocked);
        cui_end_box(ui);
    }
}

static Cursor
hand_cursor(Display *display, Window window, bool closed)
{
    /* '#' is the outline and '.' is the fill in these X11 cursor bitmaps. */
    static const char open_hand[16][17] = {
        "                ", "      #         ", "     #.# #      ", "     #.# #.#    ",
        "   # #.# #.# #  ", "  #.##.###.##.# ", "  #...........# ", "   #..........# ",
        " ## #.........# ", "#..##.........# ", " #...........#  ", "  #..........#  ",
        "   #........#   ", "    #.......#   ", "     #######    ", "                "
    };
    static const char closed_hand[16][17] = {
        "                ", "                ", "      ###       ", "    ##...###    ",
        "   #...#...###  ", "  #..#...#....# ", " #.....#...#..# ", " #.........#..# ",
        "  ###.........# ", " #............# ", "  #..........#  ", "   #.........#  ",
        "    #.......#   ", "    #.......#   ", "     #######    ", "                "
    };
    const char (*shape)[17] = closed ? closed_hand : open_hand;
    char source[32] = {0}, mask[32] = {0};
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            int byte = y * 2 + x / 8, bit = 1 << (x % 8);
            if (shape[y][x] == '#') source[byte] |= bit;
            if (shape[y][x] == '#' || shape[y][x] == '.') mask[byte] |= bit;
        }
    }
    Pixmap pixels = XCreateBitmapFromData(display, window, source, 16, 16);
    Pixmap visible = XCreateBitmapFromData(display, window, mask, 16, 16);
    XColor black = {0}, white = {.red = 65535, .green = 65535, .blue = 65535};
    Cursor cursor = XCreatePixmapCursor(display, pixels, visible, &black, &white, 7, 7);
    XFreePixmap(display, pixels);
    XFreePixmap(display, visible);
    return cursor;
}

static void
publish_cursor(Editor *e, cui_cursor cursor)
{
    if (cursor == e->last_cursor) return;
    e->last_cursor = cursor;
    if (cursor <= CUI_CURSOR_GRABBING && e->cursor[cursor])
        XDefineCursor(e->x.display, e->window, e->cursor[cursor]);
    else XUndefineCursor(e->x.display, e->window);
    /* The implicit X11 button grab keeps the old cursor until it is updated. */
    if (cursor == CUI_CURSOR_GRABBING)
        XChangeActivePointerGrab(e->x.display, PointerMotionMask | ButtonReleaseMask,
                                 e->cursor[cursor], CurrentTime);
}

static void
draw(Editor *e)
{
    int w = ui_width(e), h = ui_height(e);
    Theme t = e->paint.theme;
    cui_context *ui = e->paint.ui;
    if (!cui_begin_frame(ui, (float)w, (float)h, .016f)) return;
    e->drawer_animating = false;
    bool pending = e->live.remaining > 0;
    bool modal = e->dialog != NO_DIALOG && !pending;
    cui_begin_box(ui, cui_id_from(ui, "window"), (cui_box){.width = (float)w, .height = (float)h});
    cui_begin_absolute_box(ui, 0, (cui_box){.inert = modal}, (cui_rect){0, 0, w, h});
    switch (e->page) {
    case DISPLAYS: draw_displays(e, pending); break;
    case PRESETS_PAGE: draw_presets(e, pending); break;
    case ARRANGE: draw_arrangements(e, pending); break;
    case DISPLAY_MODES: draw_modes(e, pending); break;
    case SCALING: draw_scaling(e, pending); break;
    }
    float action_width = w - (e->page == DISPLAYS ? drawer_width(e) : 0);
    if (pending) {
        char confirm[96];
        snprintf(confirm, sizeof confirm, "Keep this layout?  Reverting in %ds", e->live.remaining);
        float message_y = action_width < 550 ? h - 81 : h - 53;
        float message_width = action_width - (action_width < 550 ? 48 : 235);
        label(e, (cui_rect){24, message_y, message_width, 33}, confirm, 14, t.warning, false, false);
        if (button(e, "revert", (cui_rect){action_width - 192, h - 53, 78, 33}, "Revert", ICON_NONE,
                   QUIET, false, false, false)) ask(e, REVERT, NULL);
        if (button(e, "keep", (cui_rect){action_width - 105, h - 53, 81, 33}, "Keep", ICON_NONE,
                   PRIMARY, false, false, false)) ask(e, KEEP, NULL);
    } else if (*e->notice) {
        bool actions = e->page == DISPLAYS && e->editing;
        label(e, (cui_rect){25, h - (e->page == DISPLAYS && !actions ? 79 : 52),
              action_width - (actions ? 218 : 111), 26},
              e->notice, 13, t.muted, false, false);
    }
    cui_end_box(ui);
    if (modal) {
        switch (e->dialog) {
        case NEW_PRESET: case RENAME_PRESET: draw_preset_form(e, w, h); break;
        case PRESET_ACTIONS: draw_preset_actions(e, w, h); break;
        case PRESET_INFO: case OVERWRITE_PRESET: case DELETE_PRESET: draw_preset_message(e, w, h); break;
        case NO_DIALOG: break;
        }
    }
    cui_end_box(ui);
    painter_present(&e->paint, &e->x, e->window, e->gc, cui_end_frame(ui), e->ui_scale);
    publish_cursor(e, e->dragging >= 0 ? CUI_CURSOR_GRABBING : cui_pointer_cursor(ui));
    e->frame_ready = true;
    XFlush(e->x.display);
}

static int
near_zero(int offset, int best)
{
    return abs(offset) < abs(best) ? offset : best;
}

static void
drag(Editor *e, float x, float y)
{
    Placement *p = &e->draft.output[e->dragging];
    p->x = e->from_x + (int)lroundf((x - e->start_x) / e->scale);
    p->y = e->from_y + (int)lroundf((y - e->start_y) / e->scale);
    p->x = (int)fmax(-32000, fmin(32000, p->x));
    p->y = (int)fmax(-32000, fmin(32000, p->y));
    int threshold = (int)(e->config.snap / e->scale);
    int sx = threshold + 1, sy = threshold + 1, w, h;
    dimensions(*p, &w, &h);
    for (int i = 0; i < e->draft.count; i++) {
        Placement q = e->draft.output[i];
        if (i == e->dragging || !q.enabled) continue;
        int qw, qh;
        dimensions(q, &qw, &qh);
        if (p->y <= q.y + qh + threshold && p->y + h >= q.y - threshold) {
            sx = near_zero(q.x - p->x, sx);
            sx = near_zero(q.x + qw - p->x - w, sx);
            sx = near_zero(q.x + qw - p->x, sx);
            sx = near_zero(q.x - p->x - w, sx);
        }
        if (p->x <= q.x + qw + threshold && p->x + w >= q.x - threshold) {
            sy = near_zero(q.y - p->y, sy);
            sy = near_zero(q.y + qh - p->y - h, sy);
            sy = near_zero(q.y + qh - p->y, sy);
            sy = near_zero(q.y - p->y - h, sy);
        }
    }
    if (abs(sx) <= threshold) p->x += sx;
    if (abs(sy) <= threshold) p->y += sy;
    edit(e);
}

static void
cancel_pointer(Editor *e)
{
    if (!e->pointer_down) return;
    e->pointer_down = false;
    e->dragging = -1;
    cui_queue_event(e->paint.ui, (cui_event){.type = CUI_EVENT_CANCEL});
}

static void
handle_pointer(Editor *e, XEvent event)
{
    bool motion = event.type == MotionNotify;
    bool press = event.type == ButtonPress;
    unsigned state = motion ? event.xmotion.state : event.xbutton.state;
    float x = (motion ? event.xmotion.x : event.xbutton.x) / e->ui_scale;
    float y = (motion ? event.xmotion.y : event.xbutton.y) / e->ui_scale;
    if (state & Mod4Mask) {
        cancel_pointer(e);
        return;
    }
    if (!motion && event.xbutton.button != Button1) {
        bool pager = e->dialog == NO_DIALOG && (e->page == PRESETS_PAGE || e->page == DISPLAY_MODES);
        if (press && pager && event.xbutton.button == Button4 && e->offset > 0) e->offset--;
        if (press && pager && event.xbutton.button == Button5) e->offset++;
        return;
    }
    if (!motion && !press && !e->pointer_down) return;
    if (press) e->drag_moved = false;
    if (!motion) e->pointer_down = press;
    cui_queue_event(e->paint.ui, (cui_event){
        .type = motion ? CUI_EVENT_POINTER_MOVE : (press ? CUI_EVENT_POINTER_DOWN : CUI_EVENT_POINTER_UP),
        .x = x, .y = y});
    if (!e->live.remaining && e->page == DISPLAYS && press && inside(e->canvas, x, y)) {
        int found = -1;
        if (e->selected >= 0 && inside(e->tiles[e->selected], x, y)) found = e->selected;
        else for (int i = e->draft.count - 1; i >= 0; i--)
            if (inside(e->tiles[i], x, y)) { found = i; break; }
        if (found >= 0) {
            Placement p = e->draft.output[found];
            if (p.enabled && !e->mirrored) {
                e->dragging = found;
                e->start_x = x;
                e->start_y = y;
                e->from_x = p.x;
                e->from_y = p.y;
            }
        }
    }
    if (!press && e->dragging >= 0 &&
        (e->drag_moved || fabsf(x - e->start_x) > 2 || fabsf(y - e->start_y) > 2)) {
        e->drag_moved = true;
        drag(e, x, y);
    }
    if (!motion && !press) e->dragging = -1;
}

static void
keyboard(Editor *e, XKeyEvent event)
{
    KeySym symbol;
    char bytes[16];
    int n = XLookupString(&event, bytes, sizeof bytes, &symbol, NULL);
    bool down = event.type == KeyPress;
    if (event.state & Mod4Mask) return;
    if (symbol == XK_Return && !down && e->save_enter) {
        e->save_enter = false;
        return;
    }
    if (down && symbol == XK_Escape) {
        if (e->live.remaining) ask(e, REVERT, NULL);
        else if (e->dialog != NO_DIALOG) e->dialog = NO_DIALOG;
        else if (e->page != DISPLAYS) open_page(e, DISPLAYS);
        else if (e->selected >= 0) e->selected = -1;
        else e->closing = true;
        return;
    }
    if ((e->dialog == NEW_PRESET || e->dialog == RENAME_PRESET) && !e->live.remaining && down && (e->focus_name ||
        cui_focused(e->paint.ui) == cui_id_from(e->paint.ui, "preset-name"))) {
        size_t length = strlen(e->name);
        bool printable = n == 1 && bytes[0] >= 32 && bytes[0] <= 126 && !(event.state & ControlMask);
        if ((event.state & ControlMask) && (symbol == XK_a || symbol == XK_A)) {
            e->select_name = length > 0;
            e->caret = length;
            return;
        }
        if (e->select_name) {
            if (symbol == XK_Left || symbol == XK_Right || symbol == XK_Home || symbol == XK_End) {
                e->caret = symbol == XK_Left || symbol == XK_Home ? 0 : length;
                e->select_name = false;
                return;
            }
            if (symbol == XK_BackSpace || symbol == XK_Delete || printable) {
                *e->name = 0;
                length = e->caret = 0;
                e->select_name = false;
            }
        }
        switch (symbol) {
        case XK_Return:
            e->save_enter = true;
            if (length) save_preset_dialog(e);
            return;
        case XK_Home: e->caret = 0; return;
        case XK_End: e->caret = length; return;
        case XK_Left: if (e->caret) e->caret--; return;
        case XK_Right: if (e->caret < length) e->caret++; return;
        case XK_BackSpace:
            if (e->caret) {
                memmove(e->name + e->caret - 1, e->name + e->caret, length - e->caret + 1);
                e->caret--;
            }
            return;
        case XK_Delete:
            if (e->caret < length)
                memmove(e->name + e->caret, e->name + e->caret + 1, length - e->caret);
            return;
        default:
            if (printable && length < NAME - 1) {
                memmove(e->name + e->caret + 1, e->name + e->caret, length - e->caret + 1);
                e->name[e->caret++] = bytes[0] == ' ' ? '-' : bytes[0];
                return;
            }
        }
    }
    if (down && e->page == DISPLAYS && !e->live.remaining && e->selected >= 0 &&
        (symbol == XK_Left || symbol == XK_Right || symbol == XK_Up || symbol == XK_Down)) {
        Placement *p = &e->draft.output[e->selected];
        if (p->enabled && !e->mirrored) {
            int by = event.state & ShiftMask ? 100 : 20;
            int direction = symbol == XK_Left || symbol == XK_Up ? -1 : 1;
            int *coordinate = symbol == XK_Left || symbol == XK_Right ? &p->x : &p->y;
            *coordinate = (int)fmax(-32000, fmin(32000, *coordinate + direction * by));
            edit(e);
        }
        return;
    }
    cui_key key = symbol == XK_Tab || symbol == XK_ISO_Left_Tab ? CUI_KEY_TAB :
        (symbol == XK_Return ? CUI_KEY_ENTER : (symbol == XK_space ? CUI_KEY_SPACE : CUI_KEY_NONE));
    if (key != CUI_KEY_NONE)
        cui_queue_event(e->paint.ui, (cui_event){.type = down ? CUI_EVENT_KEY_DOWN : CUI_EVENT_KEY_UP,
            .key = key, .modifiers = (event.state & ShiftMask) ? CUI_MOD_SHIFT : 0});
}

static void
wake_editor(Editor *e)
{
    Display *d = e->x.display;
    XWindowAttributes attrs;
    int x, y;
    Window child;
    if (!XGetWindowAttributes(d, e->window, &attrs) ||
        !XTranslateCoordinates(d, e->window, e->x.root, 0, 0, &x, &y, &child)) return;
    bool visible = false;
    for (int i = 0; i < e->base.count; i++) {
        Placement p = e->base.output[i];
        if (!p.enabled) continue;
        int w, h;
        dimensions(p, &w, &h);
        if (x < p.x + w && x + attrs.width > p.x && y < p.y + h && y + attrs.height > p.y) {
            visible = true;
            break;
        }
    }
    /* mwm moves windows on other tags off-screen. Withdraw so mapping manages it on this tag. */
    if (!visible || attrs.map_state != IsViewable) {
        XWithdrawWindow(d, e->window, e->x.screen);
        keep_visible(e);
    }
    XMapRaised(d, e->window);
    XEvent active = {.xclient = {.type = ClientMessage, .window = e->window, .display = d,
        .message_type = XInternAtom(d, "_NET_ACTIVE_WINDOW", False), .format = 32}};
    active.xclient.data.l[0] = 2;
    XSendEvent(d, e->x.root, False, SubstructureRedirectMask | SubstructureNotifyMask, &active);
    XFlush(d);
}

static void
send_wake(Editor *e, Window existing)
{
    Display *d = e->x.display;
    XEvent event = {.xclient = {.type = ClientMessage, .window = existing,
        .message_type = e->wake, .display = d, .format = 32}};
    XSendEvent(d, existing, False, NoEventMask, &event);
}

int
editor_main(void)
{
    static Editor e;
    e.dragging = -1;
    e.selected = -1;
    char error[ERROR_SIZE];
    if (!config_load(&e.config, error) || !x11_open(&e.x, error)) {
        fprintf(stderr, "undocked: %s\n", error);
        return 1;
    }
    Display *d = e.x.display;
    char selection_name[64];
    snprintf(selection_name, sizeof selection_name, "_UNDOCKED_EDITOR_S%d", e.x.screen);
    Atom selection = XInternAtom(d, selection_name, False);
    e.wake = XInternAtom(d, "_UNDOCKED_SHOW_EDITOR", False);
    XGrabServer(d);
    Window existing = XGetSelectionOwner(d, selection);
    if (existing) send_wake(&e, existing);
    XUngrabServer(d);
    if (existing) {
        XCloseDisplay(d);
        return 0;
    }
    XFlush(d);
    if (!ask(&e, GET, NULL)) {
        fprintf(stderr, "undocked: %s\n", e.notice);
        XCloseDisplay(d);
        return 1;
    }
    cui_rect area = window_area(&e, 0, 0);
    e.dpi = x11_dpi(&e.x);
    e.dpi_scale = (float)fmax(.5, fmin(4, e.dpi / 96));
    e.ui_scale = fit_scale(&e, area);
    int width = fit_size(e.config.width, e.ui_scale, area.w);
    int height = fit_size(e.config.height, e.ui_scale, area.h);
    if (!painter_open(&e.paint, &e.x, &e.config, width, height)) {
        fprintf(stderr, "undocked: Could not initialize the CUI renderer.\n");
        XCloseDisplay(d);
        return 1;
    }
    int left = (int)(area.x + (area.w - width) / 2), top = (int)(area.y + (area.h - height) / 2);
    e.window = XCreateSimpleWindow(d, e.x.root, left > 0 ? left : 0, top > 0 ? top : 0,
        (unsigned)width, (unsigned)height, 0, 0, 0);
    e.gc = XCreateGC(d, e.window, 0, NULL);
    e.cursor[CUI_CURSOR_POINTER] = XCreateFontCursor(d, XC_hand2);
    e.cursor[CUI_CURSOR_TEXT] = XCreateFontCursor(d, XC_xterm);
    e.cursor[CUI_CURSOR_GRAB] = hand_cursor(d, e.window, false);
    e.cursor[CUI_CURSOR_GRABBING] = hand_cursor(d, e.window, true);
    x11_class(&e.x, e.window, "undocked", "Undocked");
    XStoreName(d, e.window, "Undocked");
    Atom dialog = XInternAtom(d, "_NET_WM_WINDOW_TYPE_DIALOG", False);
    XChangeProperty(d, e.window, XInternAtom(d, "_NET_WM_WINDOW_TYPE", False),
                    XA_ATOM, 32, PropModeReplace, (unsigned char *)&dialog, 1);
    window_hints(&e, width, height);
    e.close = XInternAtom(d, "WM_DELETE_WINDOW", False);
    e.protocols = XInternAtom(d, "WM_PROTOCOLS", False);
    XSetWMProtocols(d, e.window, &e.close, 1);
    XSelectInput(d, e.window, ExposureMask | StructureNotifyMask | ButtonPressMask | ButtonReleaseMask |
        PointerMotionMask | KeyPressMask | KeyReleaseMask | EnterWindowMask | LeaveWindowMask | FocusChangeMask);
    Window resource_root = RootWindow(d, 0);
    XSelectInput(d, resource_root, PropertyChangeMask);
    XGrabServer(d);
    existing = XGetSelectionOwner(d, selection);
    if (existing) send_wake(&e, existing);
    else XSetSelectionOwner(d, selection, e.window, CurrentTime);
    XUngrabServer(d);
    if (existing) {
        painter_close(&e.paint);
        XCloseDisplay(d);
        return 0;
    }
    XMapRaised(d, e.window);
    bool dirty = true;
    long long next = 0, next_frame = 0;
    while (!e.closing) {
        while (XPending(d)) {
            XEvent event;
            XNextEvent(d, &event);
            switch (event.type) {
            case ClientMessage:
                if (event.xclient.window != e.window || event.xclient.format != 32) break;
                if (event.xclient.message_type == e.wake) {
                    wake_editor(&e);
                    dirty = true;
                    next = 0;
                } else if (event.xclient.message_type == e.protocols &&
                           (Atom)event.xclient.data.l[0] == e.close) e.closing = true;
                break;
            case DestroyNotify:
                if (event.xdestroywindow.window == e.window) e.closing = true;
                break;
            case SelectionClear:
                if (event.xselectionclear.selection == selection) e.closing = true;
                break;
            case ConfigureNotify:
                if (event.xconfigure.width != e.paint.width || event.xconfigure.height != e.paint.height) {
                    painter_resize(&e.paint, &e.x, event.xconfigure.width, event.xconfigure.height);
                    dirty = true;
                }
                break;
            case Expose:
                if (!dirty && e.frame_ready && !event.xexpose.count) {
                    painter_repaint(&e.paint, &e.x, e.window, e.gc);
                    XFlush(d);
                }
                break;
            case ButtonPress: case ButtonRelease: case MotionNotify:
                handle_pointer(&e, event);
                dirty = true;
                break;
            case KeyPress: case KeyRelease:
                keyboard(&e, event.xkey);
                dirty = true;
                break;
            case PropertyNotify:
                if (event.xproperty.window == resource_root && event.xproperty.atom == XA_RESOURCE_MANAGER) {
                    theme_read(&e.paint.theme, &e.x, &e.config);
                    refresh_dpi(&e);
                    dirty = true;
                }
                break;
            case EnterNotify: case LeaveNotify:
                cui_queue_event(e.paint.ui, (cui_event){
                    .type = event.type == EnterNotify ? CUI_EVENT_POINTER_ENTER : CUI_EVENT_POINTER_LEAVE});
                if (event.type == EnterNotify)
                    cui_queue_event(e.paint.ui, (cui_event){.type = CUI_EVENT_POINTER_MOVE,
                        .x = event.xcrossing.x / e.ui_scale, .y = event.xcrossing.y / e.ui_scale});
                dirty = true;
                break;
            case FocusOut:
                cancel_pointer(&e);
                dirty = true;
                break;
            default:
                if (x11_change(&e.x, &event)) next = 0;
            }
        }
        long long time = now_ms();
        if (time >= next) {
            Layout before = e.base;
            int remaining = e.live.remaining;
            char previous[ERROR_SIZE];
            strcpy(previous, e.live.message);
            ask(&e, GET, NULL);
            if (refresh_dpi(&e)) dirty = true;
            if (refresh_presets(&e) || remaining != e.live.remaining || !layout_equal(&before, &e.base) ||
                strcmp(previous, e.live.message)) dirty = true;
            next = time + 400;
        }
        if ((dirty || (e.drawer_animating && time >= next_frame)) && !e.closing) {
            e.redraw = false;
            draw(&e);
            dirty = e.redraw;
            next_frame = time + 16;
        }
        if (dirty) continue;
        struct pollfd events = {ConnectionNumber(d), POLLIN, 0};
        int timeout = e.drawer_animating ? (int)fmax(0, next_frame - now_ms()) : 100;
        poll(&events, 1, timeout);
    }
    painter_close(&e.paint);
    XFreeGC(d, e.gc);
    XCloseDisplay(d);
    return 0;
}
