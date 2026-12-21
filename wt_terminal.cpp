// wt_terminal.cpp - WTerminal: a Linux terminal with a Windows 11-inspired interface.
// UI structure, colors, actions and keybindings are derived from the extracted
// Windows Terminal MSIX (defaults.json -> wt_schemes.h / wt_actions.h).
//
// Build:
//   ./build.sh
// or:
//   g++ -std=c++17 -O2 -Wall -Wextra -o wt-terminal wt_terminal.cpp $(pkg-config --cflags --libs gtk+-3.0 vte-2.91 libpcre2-8)

#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#include <vte/vte.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "wt_schemes.h"
#include "wt_actions.h"

namespace fs = std::filesystem;

static const char* kVersion = "0.1.0";

struct Pane;
struct Layout;
struct Tab;

struct Pane {
    VteTerminal* vte = nullptr;
    GtkWidget* scroll = nullptr;
    Tab* tab = nullptr;
    Layout* layout = nullptr;
    bool readOnly = false;
};

// A layout tree: leaves hold panes, splits hold a GtkPaned.
struct Layout {
    bool leaf = true;
    Pane* pane = nullptr;
    GtkWidget* paned = nullptr;
    Layout* a = nullptr;
    Layout* b = nullptr;
    GtkOrientation orient = GTK_ORIENTATION_HORIZONTAL;
    Layout* parent = nullptr;
    int idx = 0;  // 0 -> a, 1 -> b
    Tab* tab = nullptr;
    GtkWidget* widget() const { return leaf ? pane->scroll : paned; }
};

struct Tab {
    GtkWidget* page = nullptr;
    Layout* root = nullptr;
    Pane* focused = nullptr;
    GtkWidget* btn = nullptr;
    GtkWidget* label = nullptr;
    GtkWidget* closeBtn = nullptr;
    GtkWidget* searchRevealer = nullptr;
    GtkWidget* searchEntry = nullptr;
    std::string title;
    std::string cwd;
    std::string color;
    std::string icon = "pwsh.png";
    bool closing = false;
    bool closePending = false;
    bool zoomed = false;
};

struct Settings {
    std::string scheme = "Campbell";
    std::string font = "Cascadia Mono";
    int fontSize = 12;
    double opacity = 1.0;
    int padding = 8;
};

struct App {
    GtkWidget* window = nullptr;
    GtkWidget* headerbar = nullptr;
    GtkWidget* tabsBox = nullptr;
    GtkWidget* newTabBtn = nullptr;
    GtkWidget* dropdownBtn = nullptr;
    GtkWidget* stack = nullptr;
    GtkWidget* toastRevealer = nullptr;
    GtkWidget* toastLabel = nullptr;
    GtkWidget* palette = nullptr;
    GtkWidget* paletteEntry = nullptr;
    GtkWidget* paletteList = nullptr;
    GtkWidget* settingsDlg = nullptr;
    std::vector<Tab*> tabs;
    Tab* current = nullptr;
    Settings settings;
    std::string selfPath;
    std::string initialCwd;
    std::vector<std::string> initialCommand;
    std::string closedTitle, closedCwd;
    bool hasClosedTab = false;
    bool maximized = false;
    bool fullscreen = false;
    bool focusMode = false;
    bool alwaysOnTop = false;
    bool broadcast = false;
    bool tabsHiddenByFocus = false;
    int modalDepth = 0;
    guint toastTimer = 0;
    GtkCssProvider* bgProvider = nullptr;
};

static App g;

// ---------------------------------------------------------------- utilities

static std::string dataDir() {
    const char* env = g_getenv("WT_DATA_DIR");
    if (env && *env) return env;
    return "/usr/share/wterminal";
}

static std::string assetPath(const char* file) {
    std::string p = dataDir() + "/" + file;
    return p;
}

static bool assetExists(const std::string& p) { return fs::exists(p); }

static void showToast(const char* fmt, ...) {
    if (!g.toastRevealer) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    gtk_label_set_text(GTK_LABEL(g.toastLabel), buf);
    gtk_revealer_set_reveal_child(GTK_REVEALER(g.toastRevealer), TRUE);
    if (g.toastTimer) g_source_remove(g.toastTimer);
    g.toastTimer = g_timeout_add(2600, [](gpointer) -> gboolean {
        if (g.toastRevealer) gtk_revealer_set_reveal_child(GTK_REVEALER(g.toastRevealer), FALSE);
        g.toastTimer = 0;
        return G_SOURCE_REMOVE;
    }, nullptr);
}

static void updatePageBgCss();

static std::string configPath() {
    std::string dir = std::string(g_get_user_config_dir()) + "/wterminal";
    fs::create_directories(dir);
    return dir + "/settings.json";
}

// Load an asset image scaled to px (gtk_image_set_pixel_size does not
// constrain file-loaded pixbufs in GTK3, so scale at load time).
static GtkWidget* imageFromAsset(const std::string& path, int px) {
    GdkPixbuf* pb = gdk_pixbuf_new_from_file_at_scale(path.c_str(), px, px, TRUE, nullptr);
    if (!pb) return gtk_image_new_from_icon_name("utilities-terminal", GTK_ICON_SIZE_MENU);
    GtkWidget* img = gtk_image_new_from_pixbuf(pb);
    g_object_unref(pb);
    return img;
}

static std::string jsonString(const std::string& src, const std::string& key, const std::string& def) {
    std::string pat = "\"" + key + "\"";
    size_t p = src.find(pat);
    if (p == std::string::npos) return def;
    size_t c = src.find(':', p + pat.size());
    if (c == std::string::npos) return def;
    size_t q1 = src.find('"', c + 1);
    if (q1 == std::string::npos) return def;
    size_t q2 = src.find('"', q1 + 1);
    if (q2 == std::string::npos) return def;
    return src.substr(q1 + 1, q2 - q1 - 1);
}

static double jsonNumber(const std::string& src, const std::string& key, double def) {
    std::string pat = "\"" + key + "\"";
    size_t p = src.find(pat);
    if (p == std::string::npos) return def;
    size_t c = src.find(':', p + pat.size());
    if (c == std::string::npos) return def;
    char* end = nullptr;
    double v = std::strtod(src.c_str() + c + 1, &end);
    return end != src.c_str() + c + 1 ? v : def;
}

static void loadSettings() {
    std::ifstream in(configPath());
    if (!in) return;
    std::stringstream ss;
    ss << in.rdbuf();
    std::string s = ss.str();
    g.settings.scheme = jsonString(s, "scheme", g.settings.scheme);
    g.settings.font = jsonString(s, "font", g.settings.font);
    g.settings.fontSize = (int)jsonNumber(s, "fontSize", g.settings.fontSize);
    g.settings.opacity = jsonNumber(s, "opacity", g.settings.opacity);
    g.settings.padding = (int)jsonNumber(s, "padding", g.settings.padding);
}

static void saveSettings() {
    std::ostringstream o;
    o << "{\n"
      << "  \"scheme\": \"" << g.settings.scheme << "\",\n"
      << "  \"font\": \"" << g.settings.font << "\",\n"
      << "  \"fontSize\": " << g.settings.fontSize << ",\n"
      << "  \"opacity\": " << g.settings.opacity << ",\n"
      << "  \"padding\": " << g.settings.padding << "\n"
      << "}\n";
    std::ofstream out(configPath());
    out << o.str();
}

// ---------------------------------------------------------------- colors

static const WtScheme* findScheme(const std::string& name) {
    for (int i = 0; i < kWtSchemeCount; ++i)
        if (name == kWtSchemes[i].name) return &kWtSchemes[i];
    for (int i = 0; i < kWtSchemeCount; ++i)
        if (g_strcmp0(kWtSchemes[i].name, "Campbell") == 0) return &kWtSchemes[i];
    return &kWtSchemes[0];
}

static void applySchemeTo(VteTerminal* vte) {
    const WtScheme* s = findScheme(g.settings.scheme);
    GdkRGBA fg, bg, cursor, sel, pal[16];
    gdk_rgba_parse(&fg, s->foreground);
    gdk_rgba_parse(&bg, s->background);
    gdk_rgba_parse(&cursor, s->cursor);
    gdk_rgba_parse(&sel, s->selection);
    bg.alpha = 1.0;
    for (int i = 0; i < 16; ++i) gdk_rgba_parse(&pal[i], s->palette[i]);
    // Some schemes (Campbell, Vintage, ...) use the background color as the
    // selection color, which makes the highlight invisible. Use a visible
    // translucent highlight in that case.
    bool fallbackSel = false;
    if (!s->selection || !gdk_rgba_parse(&sel, s->selection)) sel = bg;
    double selDiff = std::fabs(sel.red - bg.red) + std::fabs(sel.green - bg.green) +
                     std::fabs(sel.blue - bg.blue);
    if (selDiff < 0.08 || sel.alpha < 0.05) {
        sel = {1.0, 1.0, 1.0, 0.38};
        fallbackSel = true;
    }
    vte_terminal_set_colors(vte, &fg, &bg, pal, 16);
    vte_terminal_set_color_cursor(vte, &cursor);
    vte_terminal_set_color_highlight(vte, &sel);
    if (fallbackSel) vte_terminal_set_color_highlight_foreground(vte, &fg);
    vte_terminal_set_color_bold(vte, &fg);
}

static void applyFontTo(VteTerminal* vte) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s %d", g.settings.font.c_str(), g.settings.fontSize);
    PangoFontDescription* d = pango_font_description_from_string(buf);
    vte_terminal_set_font(vte, d);
    pango_font_description_free(d);
}

static void applyPaddingTo(Pane* p) {
    int pad = std::clamp(g.settings.padding, 0, 48);
    GtkWidget* w = GTK_WIDGET(p->vte);
    gtk_widget_set_margin_start(w, pad);
    gtk_widget_set_margin_end(w, pad);
    gtk_widget_set_margin_top(w, pad);
    gtk_widget_set_margin_bottom(w, pad);
}

static void applyAppearanceToAll() {
    updatePageBgCss();
    for (Tab* t : g.tabs) {
        std::vector<Layout*> stack{t->root};
        while (!stack.empty()) {
            Layout* l = stack.back();
            stack.pop_back();
            if (!l) continue;
            if (l->leaf) {
                if (l->pane && l->pane->vte) {
                    applySchemeTo(l->pane->vte);
                    applyFontTo(l->pane->vte);
                    applyPaddingTo(l->pane);
                }
            } else {
                stack.push_back(l->a);
                stack.push_back(l->b);
            }
        }
    }
}

// ---------------------------------------------------------------- spawning

static std::string shellPath() {
    const char* sh = g_getenv("SHELL");
    if (sh && *sh && fs::exists(sh)) return sh;
    if (fs::exists("/bin/bash")) return "/bin/bash";
    return "/bin/sh";
}

static void onSpawnDone(VteTerminal* terminal, GPid pid, GError* error, gpointer) {
    if (error) {
        std::string msg = std::string("wterminal: could not start shell: ") + error->message + "\r\n";
        vte_terminal_feed_child(terminal, msg.c_str(), -1);
        g_error_free(error);
        return;
    }
    if (pid > 0) vte_terminal_watch_child(terminal, pid);
}

static void spawnInPane(Pane* p, const std::string& cwd, const std::vector<std::string>& command) {
    std::vector<std::string> cmd = command;
    if (cmd.empty()) cmd.push_back(shellPath());
    std::vector<char*> argv;
    for (auto& s : cmd) argv.push_back(g_strdup(s.c_str()));
    argv.push_back(nullptr);
    char** envv = g_get_environ();
    envv = g_environ_setenv(envv, "TERM", "xterm-256color", TRUE);
    envv = g_environ_setenv(envv, "COLORTERM", "truecolor", TRUE);
    std::string dir = fs::is_directory(cwd) ? cwd : g.initialCwd;
    vte_terminal_spawn_async(p->vte, VTE_PTY_DEFAULT, dir.c_str(), argv.data(), envv,
                             G_SPAWN_DEFAULT, nullptr, nullptr, nullptr, 10000, nullptr,
                             onSpawnDone, nullptr);
}

// ---------------------------------------------------------------- layout

static void closePane(Tab* t, Pane* p);
static void closeTab(Tab* t);
static void selectTab(Tab* t);
static void updateTabTitle(Tab* t);
static gboolean onVteButtonPress(GtkWidget* w, GdkEventButton* e, gpointer d);
static void onVteCommit(VteTerminal* v, const char* text, guint size, gpointer d);
static void doAction(const std::string& id);
static gboolean handleKeyPress(GdkEventKey* k);
static void focusPaneWhenReady(Pane* p);

static void leavesOf(Layout* l, std::vector<Layout*>& out) {
    if (!l) return;
    if (l->leaf) { out.push_back(l); return; }
    leavesOf(l->a, out);
    leavesOf(l->b, out);
}

static bool layoutContains(Layout* l, Pane* p) {
    if (!l) return false;
    if (l->leaf) return l->pane == p;
    return layoutContains(l->a, p) || layoutContains(l->b, p);
}

static void paneCenter(GtkWidget* w, int* cx, int* cy) {
    GtkWidget* top = gtk_widget_get_toplevel(w);
    int x = 0, y = 0;
    gtk_widget_translate_coordinates(w, top, 0, 0, &x, &y);
    GtkAllocation a;
    gtk_widget_get_allocation(w, &a);
    *cx = x + a.width / 2;
    *cy = y + a.height / 2;
}

static void onPanedAllocate(GtkWidget* paned, GtkAllocation* alloc, gpointer) {
    if (!gtk_paned_get_position(GTK_PANED(paned))) {
        int pos = alloc->width > alloc->height ? alloc->width / 2 : alloc->height / 2;
        gtk_paned_set_position(GTK_PANED(paned), pos);
    }
}

static Pane* createPane(Tab* t, const std::string& cwd, const std::vector<std::string>& cmd) {
    Pane* p = new Pane();
    p->tab = t;
    p->scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(p->scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(p->scroll), GTK_SHADOW_NONE);
    p->vte = VTE_TERMINAL(vte_terminal_new());
    g_object_set_data(G_OBJECT(p->vte), "wt-pane", p);
    applySchemeTo(p->vte);
    applyFontTo(p->vte);
    vte_terminal_set_scrollback_lines(p->vte, 9001);
    // Let the rounded page background show through the terminal area.
    vte_terminal_set_clear_background(p->vte, FALSE);
    vte_terminal_set_cursor_shape(p->vte, VTE_CURSOR_SHAPE_IBEAM);
    vte_terminal_set_cursor_blink_mode(p->vte, VTE_CURSOR_BLINK_SYSTEM);
    vte_terminal_set_allow_hyperlink(p->vte, TRUE);
    vte_terminal_set_bold_is_bright(p->vte, TRUE);
    vte_terminal_set_scroll_on_keystroke(p->vte, TRUE);
    applyPaddingTo(p);
    gtk_container_add(GTK_CONTAINER(p->scroll), GTK_WIDGET(p->vte));
    g_signal_connect(p->vte, "window-title-changed", G_CALLBACK(+[](VteTerminal* v, gpointer) {
        Pane* pp = (Pane*)g_object_get_data(G_OBJECT(v), "wt-pane");
        if (pp && pp->tab && pp->tab->focused == pp) updateTabTitle(pp->tab);
    }), nullptr);
    g_signal_connect(p->vte, "child-exited", G_CALLBACK(+[](VteTerminal* v, int, gpointer) {
        Pane* pp = (Pane*)g_object_get_data(G_OBJECT(v), "wt-pane");
        if (pp && pp->tab) closePane(pp->tab, pp);
    }), nullptr);
    g_signal_connect(p->vte, "button-press-event", G_CALLBACK(onVteButtonPress), nullptr);
    g_signal_connect(p->vte, "commit", G_CALLBACK(onVteCommit), nullptr);
    g_signal_connect(p->vte, "key-press-event", G_CALLBACK(+[](GtkWidget*, GdkEventKey* e, gpointer) -> gboolean {
        return handleKeyPress(e);
    }), nullptr);
    spawnInPane(p, cwd, cmd);
    return p;
}

static void updateWindowTitle() {
    if (!g.current) return;
    gchar* wt = nullptr;
    if (g.current->focused && g.current->focused->vte)
        g_object_get(g.current->focused->vte, "window-title", &wt, nullptr);
    const char* title = (wt && *wt) ? wt : (g.current->title.empty() ? "WTerminal" : g.current->title.c_str());
    gtk_window_set_title(GTK_WINDOW(g.window), title);
    g_free(wt);
}

static void updateTabTitle(Tab* t) {
    if (!t || !t->label) return;
    gchar* wt = nullptr;
    if (t->focused && t->focused->vte)
        g_object_get(t->focused->vte, "window-title", &wt, nullptr);
    std::string title = (wt && *wt) ? wt : (t->title.empty() ? "Terminal" : t->title);
    gtk_label_set_text(GTK_LABEL(t->label), title.c_str());
    gtk_widget_set_tooltip_text(t->btn, title.c_str());
    g_free(wt);
    if (t == g.current) updateWindowTitle();
}

static void splitFocused(Tab* t, GtkOrientation orient, bool duplicate) {
    if (!t || !t->focused) return;
    Layout* leaf = t->focused->layout;
    std::string cwd = t->focused->tab->cwd;
    Pane* np = createPane(t, cwd, duplicate ? g.initialCommand : std::vector<std::string>{});

    Layout* parent = leaf->parent;
    int idx = leaf->idx;
    GtkWidget* container = parent ? parent->paned : t->page;
    GtkWidget* old = leaf->widget();

    // Link the new tree before touching widgets so child-exited during the
    // reparent can never mistake this tab for a single-pane tab.
    Layout* sp = new Layout();
    sp->leaf = false;
    sp->orient = orient;
    sp->parent = parent;
    sp->idx = idx;
    sp->tab = t;
    sp->a = leaf;
    sp->b = nullptr;

    Layout* nl = new Layout();
    nl->leaf = true;
    nl->pane = np;
    nl->tab = t;
    np->layout = nl;
    sp->b = nl;

    leaf->parent = sp;
    leaf->idx = 0;
    nl->parent = sp;
    nl->idx = 1;
    if (parent) {
        if (idx == 0) parent->a = sp;
        else parent->b = sp;
    } else {
        t->root = sp;
    }

    GtkWidget* paned = gtk_paned_new(orient);
    sp->paned = paned;
    gtk_style_context_add_class(gtk_widget_get_style_context(paned), "wt-paned");
    g_signal_connect(paned, "size-allocate", G_CALLBACK(onPanedAllocate), nullptr);

    // Hold a reference while moving: gtk_container_remove drops the
    // container's ownership, which would otherwise finalize the VTE widget
    // (and kill its child) before it can be packed into the new paned.
    g_object_ref(old);
    if (gtk_widget_get_parent(old) == container)
        gtk_container_remove(GTK_CONTAINER(container), old);
    if (parent) {
        if (idx == 0) gtk_paned_pack1(GTK_PANED(container), paned, TRUE, FALSE);
        else gtk_paned_pack2(GTK_PANED(container), paned, TRUE, FALSE);
    } else {
        gtk_box_pack_start(GTK_BOX(container), paned, TRUE, TRUE, 0);
    }
    gtk_paned_pack1(GTK_PANED(paned), old, TRUE, FALSE);
    g_object_unref(old);
    gtk_paned_pack2(GTK_PANED(paned), np->scroll, TRUE, FALSE);
    gtk_widget_show_all(np->scroll);
    gtk_widget_show(paned);

    t->focused = np;
    focusPaneWhenReady(np);
}

static void collapseLayout(Layout* node) {
    // Remove a leaf from the tree; sibling takes its place.
    Layout* parent = node->parent;
    if (!parent) return;
    Layout* sibling = (node->idx == 0) ? parent->b : parent->a;
    GtkWidget* container = parent->parent ? parent->parent->paned : parent->tab->page;
    GtkWidget* sibw = sibling->widget();
    g_object_ref(sibw);
    if (gtk_widget_get_parent(sibw) == parent->paned)
        gtk_container_remove(GTK_CONTAINER(parent->paned), sibw);
    if (gtk_widget_get_parent(parent->paned) == container)
        gtk_container_remove(GTK_CONTAINER(container), parent->paned);
    if (parent->parent) {
        if (parent->idx == 0) gtk_paned_pack1(GTK_PANED(container), sibw, TRUE, FALSE);
        else gtk_paned_pack2(GTK_PANED(container), sibw, TRUE, FALSE);
        if (parent->idx == 0) parent->parent->a = sibling;
        else parent->parent->b = sibling;
    } else {
        gtk_box_pack_start(GTK_BOX(container), sibw, TRUE, TRUE, 0);
        parent->tab->root = sibling;
    }
    sibling->parent = parent->parent;
    sibling->idx = parent->idx;
    gtk_widget_show(sibw);
    g_object_unref(sibw);
}

static void closePane(Tab* t, Pane* p) {
    if (!t || !p) return;
    if (t->root->leaf) {
        closeTab(t);
        return;
    }
    std::vector<Layout*> leaves;
    leavesOf(t->root, leaves);
    Layout* node = p->layout;
    if (!node) return;
    // Choose a new focus before removing.
    Pane* next = nullptr;
    for (Layout* l : leaves) if (l != node) { next = l->pane; break; }
    collapseLayout(node);
    delete p;
    delete node;
    if (next) {
        t->focused = next;
        focusPaneWhenReady(next);
    }
    updateTabTitle(t);
}

static void focusDirection(Tab* t, const char* dir) {
    if (!t || !t->focused) return;
    std::vector<Layout*> leaves;
    leavesOf(t->root, leaves);
    if (leaves.size() < 2) return;
    int fx, fy;
    paneCenter(t->focused->scroll, &fx, &fy);
    Layout* best = nullptr;
    double bestScore = 1e18;
    for (Layout* l : leaves) {
        if (l->pane == t->focused) continue;
        int x, y;
        paneCenter(l->pane->scroll, &x, &y);
        int dx = x - fx, dy = y - fy;
        bool ok = false;
        if (!strcmp(dir, "left")) ok = dx < -2;
        else if (!strcmp(dir, "right")) ok = dx > 2;
        else if (!strcmp(dir, "up")) ok = dy < -2;
        else if (!strcmp(dir, "down")) ok = dy > 2;
        else if (!strcmp(dir, "previous")) ok = true;
        if (!ok) continue;
        double main = (!strcmp(dir, "left") || !strcmp(dir, "right")) ? std::abs(dx) : std::abs(dy);
        double cross = (!strcmp(dir, "left") || !strcmp(dir, "right")) ? std::abs(dy) : std::abs(dx);
        double score = (!strcmp(dir, "previous")) ? 0 : main + cross * 2.0;
        if (score < bestScore) { bestScore = score; best = l; }
    }
    if (best) {
        t->focused = best->pane;
        gtk_widget_grab_focus(GTK_WIDGET(best->pane->vte));
    }
}

static void resizeFocused(Tab* t, const char* dir) {
    if (!t || !t->focused) return;
    GtkOrientation want = (!strcmp(dir, "left") || !strcmp(dir, "right"))
                              ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL;
    Layout* l = t->focused->layout;
    while (l && l->parent) {
        if (!l->parent->leaf && l->parent->orient == want) break;
        l = l->parent;
    }
    if (!l || !l->parent) return;
    GtkPaned* paned = GTK_PANED(l->parent->paned);
    int pos = gtk_paned_get_position(paned);
    int sign = (!strcmp(dir, "left") || !strcmp(dir, "up")) ? -1 : 1;
    gtk_paned_set_position(paned, std::max(10, pos + sign * 24));
}

static void zoomWalk(Layout* node, Pane* keep, bool hide) {
    if (!node || node->leaf) return;
    bool inA = layoutContains(node->a, keep);
    Layout* other = inA ? node->b : node->a;
    if (hide) gtk_widget_hide(other->widget());
    else gtk_widget_show(other->widget());
    zoomWalk(inA ? node->a : node->b, keep, hide);
}

static void toggleZoom(Tab* t) {
    if (!t) return;
    if (t->zoomed) { zoomWalk(t->root, t->focused, false); t->zoomed = false; showToast("Pane zoom off"); }
    else { zoomWalk(t->root, t->focused, true); t->zoomed = true; showToast("Pane zoom on"); }
}

static void swapFocused(Tab* t, const char* dir) {
    if (!t || !t->focused) return;
    std::vector<Layout*> leaves;
    leavesOf(t->root, leaves);
    if (leaves.size() < 2) return;
    int fx, fy;
    paneCenter(t->focused->scroll, &fx, &fy);
    Layout* best = nullptr;
    double bestScore = 1e18;
    for (Layout* l : leaves) {
        if (l->pane == t->focused) continue;
        int x, y;
        paneCenter(l->pane->scroll, &x, &y);
        int dx = x - fx, dy = y - fy;
        bool ok = false;
        if (!strcmp(dir, "left")) ok = dx < -2;
        else if (!strcmp(dir, "right")) ok = dx > 2;
        else if (!strcmp(dir, "up")) ok = dy < -2;
        else if (!strcmp(dir, "down")) ok = dy > 2;
        else ok = true;
        if (!ok) continue;
        double score = std::abs(dx) + std::abs(dy) * 2.0;
        if (score < bestScore) { bestScore = score; best = l; }
    }
    if (!best) return;
    Pane* a = t->focused;
    Pane* b = best->pane;
    GtkWidget* wa = GTK_WIDGET(a->vte);
    GtkWidget* wb = GTK_WIDGET(b->vte);
    g_object_ref(wa); g_object_ref(wb);
    gtk_container_remove(GTK_CONTAINER(a->scroll), wa);
    gtk_container_remove(GTK_CONTAINER(b->scroll), wb);
    gtk_container_add(GTK_CONTAINER(a->scroll), wb);
    gtk_container_add(GTK_CONTAINER(b->scroll), wa);
    std::swap(a->vte, b->vte);
    std::swap(a->readOnly, b->readOnly);
    g_object_set_data(G_OBJECT(a->vte), "wt-pane", a);
    g_object_set_data(G_OBJECT(b->vte), "wt-pane", b);
    g_object_unref(wa);
    g_object_unref(wb);
    t->focused = b;
    gtk_widget_grab_focus(GTK_WIDGET(b->vte));
    showToast("Pane swapped");
}

// ---------------------------------------------------------------- tabs

static bool g_tabSync = false;

static gboolean closeTabIdle(gpointer data) {
    Tab* t = (Tab*)data;
    if (std::find(g.tabs.begin(), g.tabs.end(), t) != g.tabs.end()) closeTab(t);
    return G_SOURCE_REMOVE;
}

// True when the button event lands inside widget w. Widgets here share one
// GdkWindow, so a nested event box or button never receives clicks of its own:
// the outer tab button receives them and must test the close area itself.
static bool eventHitsWidget(GtkWidget* w, GdkEventButton* e) {
    if (!w || !gtk_widget_get_realized(w)) return false;
    GtkWidget* top = gtk_widget_get_toplevel(w);
    if (!top || !gtk_widget_get_realized(top)) return false;
    int cx = 0, cy = 0;
    if (!gtk_widget_translate_coordinates(w, top, 0, 0, &cx, &cy)) return false;
    int ox = 0, oy = 0;
    gdk_window_get_origin(gtk_widget_get_window(top), &ox, &oy);
    GtkAllocation a;
    gtk_widget_get_allocation(w, &a);
    double rx = 0, ry = 0;
    gdk_event_get_root_coords((GdkEvent*)e, &rx, &ry);
    return rx >= ox + cx && rx < ox + cx + a.width &&
           ry >= oy + cy && ry < oy + cy + a.height;
}

static gboolean grabFocusIdle(gpointer data) {
    GtkWidget* w = GTK_WIDGET(data);
    if (gtk_widget_get_realized(w) && gtk_widget_get_visible(w))
        gtk_widget_grab_focus(w);
    g_object_unref(w);
    return G_SOURCE_REMOVE;
}

static void focusPaneWhenReady(Pane* p) {
    if (!p || !p->vte) return;
    GtkWidget* v = GTK_WIDGET(p->vte);
    if (gtk_widget_get_realized(v)) {
        gtk_widget_grab_focus(v);
    } else {
        g_object_ref(v);
        g_idle_add(grabFocusIdle, v);
    }
}

static void selectTab(Tab* t) {
    if (!t) return;
    g.current = t;
    gtk_stack_set_visible_child(GTK_STACK(g.stack), t->page);
    g_tabSync = true;
    for (Tab* o : g.tabs)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(o->btn), o == t);
    g_tabSync = false;
    if (t->focused) focusPaneWhenReady(t->focused);
    updateWindowTitle();
}

static void onTabClicked(GtkToggleButton* b, gpointer data) {
    if (g_tabSync) return;
    Tab* t = (Tab*)data;
    if (!gtk_toggle_button_get_active(b)) {
        g_tabSync = true;
        gtk_toggle_button_set_active(b, TRUE);
        g_tabSync = false;
        return;
    }
    selectTab(t);
}


static Tab* createTab(const std::string& cwd, const std::vector<std::string>& cmd, int insertAt = -1,
                      const std::string& iconName = "pwsh.png") {
    Tab* t = new Tab();
    t->cwd = fs::is_directory(cwd) ? cwd : g.initialCwd;
    t->title = "Terminal";
    t->icon = iconName;

    GtkWidget* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(page), "wt-body");
    t->page = page;

    // Search bar (hidden until Ctrl+Shift+F).
    GtkWidget* rev = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(rev), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    GtkWidget* bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(bar), "wt-search");
    GtkWidget* entry = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Find");
    GtkWidget* prev = gtk_button_new_from_icon_name("go-up-symbolic", GTK_ICON_SIZE_SMALL_TOOLBAR);
    GtkWidget* next = gtk_button_new_from_icon_name("go-down-symbolic", GTK_ICON_SIZE_SMALL_TOOLBAR);
    GtkWidget* close = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_SMALL_TOOLBAR);
    for (GtkWidget* b : {prev, next, close})
        gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
    gtk_box_pack_start(GTK_BOX(bar), entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(bar), prev, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), next, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), close, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(rev), bar);
    gtk_box_pack_start(GTK_BOX(page), rev, FALSE, FALSE, 0);
    t->searchRevealer = rev;
    t->searchEntry = entry;

    g_signal_connect(entry, "search-changed", G_CALLBACK(+[](GtkSearchEntry* e, gpointer d) {
        Tab* tt = (Tab*)d;
        if (!tt->focused) return;
        const char* text = gtk_entry_get_text(GTK_ENTRY(e));
        if (!text || !*text) {
            vte_terminal_search_set_regex(tt->focused->vte, nullptr, 0);
            return;
        }
        GError* err = nullptr;
        VteRegex* re = vte_regex_new_for_search(text, -1,
                                                PCRE2_UTF | PCRE2_MULTILINE | PCRE2_CASELESS, &err);
        if (re) {
            vte_terminal_search_set_regex(tt->focused->vte, re, 0);
            vte_terminal_search_find_next(tt->focused->vte);
            vte_regex_unref(re);
        } else if (err) {
            g_error_free(err);
        }
    }), t);
    g_signal_connect(prev, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        Tab* tt = (Tab*)d;
        if (tt->focused) vte_terminal_search_find_previous(tt->focused->vte);
    }), t);
    g_signal_connect(next, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        Tab* tt = (Tab*)d;
        if (tt->focused) vte_terminal_search_find_next(tt->focused->vte);
    }), t);
    g_signal_connect(close, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        Tab* tt = (Tab*)d;
        gtk_revealer_set_reveal_child(GTK_REVEALER(tt->searchRevealer), FALSE);
        if (tt->focused) {
            vte_terminal_search_set_regex(tt->focused->vte, nullptr, 0);
            gtk_widget_grab_focus(GTK_WIDGET(tt->focused->vte));
        }
    }), t);

    // First pane.
    Pane* p = createPane(t, t->cwd, cmd);
    Layout* l = new Layout();
    l->leaf = true;
    l->pane = p;
    l->tab = t;
    p->layout = l;
    t->root = l;
    t->focused = p;
    gtk_box_pack_start(GTK_BOX(page), p->scroll, TRUE, TRUE, 0);

    gtk_stack_add_named(GTK_STACK(g.stack), page, g_strdup_printf("tab-%p", (void*)t));

    // Tab strip button.
    GtkWidget* btn = gtk_toggle_button_new();
    gtk_button_set_relief(GTK_BUTTON(btn), GTK_RELIEF_NONE);
    gtk_widget_set_can_focus(btn, FALSE);
    gtk_widget_set_valign(btn, GTK_ALIGN_FILL);
    gtk_style_context_add_class(gtk_widget_get_style_context(btn), "wt-tab");
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* icon = nullptr;
    std::string iconPath = assetPath(t->icon.c_str());
    if (assetExists(iconPath)) {
        icon = imageFromAsset(iconPath, 16);
    } else {
        icon = gtk_image_new_from_icon_name("utilities-terminal", GTK_ICON_SIZE_MENU);
    }
    GtkWidget* label = gtk_label_new("Terminal");
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 22);
    // Close target: a plain box. Nested buttons and event boxes inside the tab
    // toggle button never receive clicks here, so the tab button's own
    // button-press handler checks whether the press is inside this box and
    // closes the tab instead of toggling it.
    GtkWidget* closeBtn = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_valign(closeBtn, GTK_ALIGN_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(closeBtn), "wt-tab-close");
    gtk_widget_set_tooltip_text(closeBtn, "Close tab");
    GtkWidget* closeGlyph = gtk_image_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    gtk_image_set_pixel_size(GTK_IMAGE(closeGlyph), 12);
    gtk_box_pack_start(GTK_BOX(closeBtn), closeGlyph, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), icon, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), label, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), closeBtn, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(btn), box);
    t->btn = btn;
    t->label = label;
    t->closeBtn = closeBtn;
    g_signal_connect(btn, "clicked", G_CALLBACK(onTabClicked), t);
    g_signal_connect(btn, "button-press-event", G_CALLBACK(+[](GtkWidget*, GdkEventButton* e, gpointer data) -> gboolean {
        Tab* tt = (Tab*)data;
        if (e->button != 1 || !eventHitsWidget(tt->closeBtn, e)) return FALSE;
        // Close after the event finishes, so the widget is not destroyed
        // while GTK is still dispatching this press.
        if (!tt->closePending) {
            tt->closePending = true;
            g_idle_add(closeTabIdle, tt);
        }
        return TRUE;   // consume the press so the tab never toggles
    }), t);

    if (insertAt >= 0 && insertAt < (int)g.tabs.size()) {
        g.tabs.insert(g.tabs.begin() + insertAt, t);
        gtk_box_pack_start(GTK_BOX(g.tabsBox), btn, FALSE, FALSE, 0);
        gtk_box_reorder_child(GTK_BOX(g.tabsBox), btn, insertAt);
    } else {
        g.tabs.push_back(t);
        gtk_box_pack_start(GTK_BOX(g.tabsBox), btn, FALSE, FALSE, 0);
    }
    gtk_widget_show_all(btn);
    // Show the new page and its terminal; without this the stack keeps
    // showing the old tab when a new tab is added.
    gtk_widget_show_all(page);

    selectTab(t);
    updateTabTitle(t);
    return t;
}

static void closeTab(Tab* t) {
    if (!t || t->closing) return;
    t->closing = true;
    auto it = std::find(g.tabs.begin(), g.tabs.end(), t);
    int idx = it == g.tabs.end() ? -1 : (int)(it - g.tabs.begin());
    g.closedTitle = t->title;
    g.closedCwd = t->cwd;
    g.hasClosedTab = true;
    if (it != g.tabs.end()) g.tabs.erase(it);
    gtk_widget_destroy(t->btn);
    gtk_widget_destroy(t->page);
    if (g.current == t) {
        g.current = nullptr;
        if (!g.tabs.empty()) selectTab(g.tabs[std::max(0, std::min(idx, (int)g.tabs.size() - 1))]);
    }
    delete t;
    if (g.tabs.empty()) {
        gtk_widget_destroy(g.window);
    }
}

// ---------------------------------------------------------------- css

static void loadCss() {
    GtkCssProvider* p = gtk_css_provider_new();
    const char* css =
        // Window: rounded corners, shadow (Win11 corner radius 8px).
        // Win11-style rounded corners with a soft shadow; extents stay small
        // (~14px) so the WM still places the window fully on-screen.
        // Small margin + modest shadow: 8px radius, ~10px extents so the
        // WM can center the window fully on-screen.
        "decoration { border-radius: 8px; margin: 4px; "
        "  box-shadow: 0 0 0 1px rgba(0,0,0,0.85), 0 4px 14px rgba(0,0,0,0.45); }\n"
        "window { background-color: #0C0C0C; }\n"
        "window.wt-main-window { background-color: transparent; }\n"
        // Title bar / tab row: Windows Terminal TabViewBackground (App.xaml, dark) = #2e2e2e.
        "headerbar { background-color: #2E2E2E; background-image: none; border: none; "
        "  box-shadow: inset 0 -1px 0 rgba(0,0,0,0.10); padding: 0 0 0 4px; margin: 0; "
        "  min-height: 40px; border-radius: 8px 8px 0 0; "
        "  font-family: 'Segoe UI Variable Text', 'Segoe UI', 'Cantarell', 'Noto Sans', sans-serif; "
        "  font-size: 12px; }\n"
        // Caption buttons: 46x40, SubtleFillColorSecondary hover, close #C42B1C.
        "headerbar .titlebutton { min-width: 46px; min-height: 40px; margin: 0; padding: 0; "
        "  border-radius: 0; background-color: transparent; background-image: none; "
        "  box-shadow: none; border: none; color: #FFFFFF; }\n"
        "headerbar .titlebutton:hover { background-color: rgba(255,255,255,0.06); }\n"
        "headerbar .titlebutton:active { background-color: rgba(255,255,255,0.04); }\n"
        "headerbar .titlebutton.close { border-top-right-radius: 8px; }\n"
        "headerbar .titlebutton.close:hover { background-color: #C42B1C; color: #FFFFFF; }\n"
        "headerbar .titlebutton.close:active { background-color: rgba(196,43,28,0.90); }\n"
        "box.wt-title { padding: 0; margin: 0; }\n"
        "box.wt-tabs { margin: 0; }\n"
        // Tabs: 32px tall, bottom-aligned under an 8px top strip; selected #282828
        // (SolidBackgroundFillColorTertiary), 1px stroke, rounded top corners.
        "button.wt-tab { background-color: transparent; background-image: none; border: none; "
        "  box-shadow: none; padding: 0 8px; margin: 0; min-height: 32px; min-width: 0; "
        "  border-radius: 8px 8px 0 0; }\n"
        "button.wt-tab:hover { background-color: rgba(255,255,255,0.06); }\n"
        "button.wt-tab:checked { background-color: #282828; "
        "  box-shadow: inset 0 1px 0 rgba(255,255,255,0.07), inset 1px 0 0 rgba(255,255,255,0.07), "
        "              inset -1px 0 0 rgba(255,255,255,0.07); }\n"
        "button.wt-tab label { color: rgba(255,255,255,0.77); font-weight: normal; }\n"
        "button.wt-tab:checked label { color: #FFFFFF; font-weight: 600; }\n"
        "button.wt-tab .wt-tab-close { background: transparent; background-image: none; "
        "  border: none; box-shadow: none; padding: 0; margin: 0 0 0 4px; min-width: 18px; "
        "  min-height: 18px; border-radius: 4px; opacity: 0; }\n"
        "button.wt-tab:hover .wt-tab-close, button.wt-tab:checked .wt-tab-close "
        "  { opacity: 1; }\n"
        "button.wt-tab .wt-tab-close:hover { background-color: rgba(255,255,255,0.06); }\n"
        "button.wt-tab .wt-tab-close:active { background-color: rgba(255,255,255,0.04); }\n"
        "button.wt-tab .wt-tab-close image { color: rgba(255,255,255,0.77); }\n"
        "button.wt-tab .wt-tab-close:hover image { color: #FFFFFF; }\n"
        // New-tab split button (plus + chevron).
        "button.wt-iconbtn { background: transparent; background-image: none; border: none; "
        "  box-shadow: none; min-width: 30px; min-height: 30px; padding: 0; margin: 0 2px 4px 2px; "
        "  border-radius: 4px; color: #FFFFFF; }\n"
        "button.wt-iconbtn:hover { background-color: rgba(255,255,255,0.06); }\n"
        "button.wt-iconbtn:active { background-color: rgba(255,255,255,0.04); }\n"
        "stack, paned, scrolledwindow, viewport { background-color: transparent; }\n"
        "paned.wt-paned > separator { background-color: #2E2E2E; min-width: 1px; min-height: 1px; }\n"
        "scrollbar { background: transparent; border: none; }\n"
        "scrollbar slider { background-color: rgba(255,255,255,0.26); border-radius: 6px; "
        "  min-width: 6px; min-height: 6px; }\n"
        "scrollbar slider:hover { background-color: rgba(255,255,255,0.42); }\n"
        ".wt-search { background-color: #282828; border-radius: 6px; margin: 6px; padding: 4px; }\n"
        ".wt-search entry { background: transparent; color: #FFFFFF; }\n"
        ".wt-search button { background: transparent; border: none; box-shadow: none; }\n"
        ".toast { background-color: #282828; color: #FFFFFF; border-radius: 8px; padding: 10px 16px; }\n"
        "menu { background-color: #2C2C2C; border: 1px solid rgba(255,255,255,0.08); padding: 4px; }\n"
        "menu menuitem { padding: 6px 10px; border-radius: 4px; }\n"
        "menu menuitem:hover { background-color: rgba(255,255,255,0.06); }\n"
        "menu label { color: #FFFFFF; }\n"
        "menu .wt-accel { color: rgba(255,255,255,0.55); }\n"
        ".wt-palette-window { background-color: transparent; }\n"
        ".wt-palette { background-color: #2C2C2C; border-radius: 8px; "
        "  border: 1px solid rgba(255,255,255,0.08); }\n"
        ".wt-palette entry { background-color: #383838; color: #FFFFFF; "
        "  border: 1px solid rgba(255,255,255,0.08); border-radius: 6px; padding: 8px 10px; }\n"
        ".wt-palette list { background: transparent; }\n"
        ".wt-palette row { padding: 6px 10px; border-radius: 4px; }\n"
        ".wt-palette row:hover { background-color: rgba(255,255,255,0.06); }\n"
        ".wt-palette row:selected { background-color: rgba(255,255,255,0.09); }\n"
        ".wt-palette row label { color: #FFFFFF; }\n"
        ".wt-palette .wt-accel { color: rgba(255,255,255,0.55); }\n";
    gtk_css_provider_load_from_data(p, css, -1, nullptr);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
                                              GTK_STYLE_PROVIDER(p),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(p);
}

// Rounded bottom corners + window opacity: each tab page paints the terminal
// background; the GtkWindow itself is transparent (RGBA visual).
static void updatePageBgCss() {
    if (!g.bgProvider) {
        g.bgProvider = gtk_css_provider_new();
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
                                                  GTK_STYLE_PROVIDER(g.bgProvider),
                                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    }
    char css[256];
    double a = std::clamp(g.settings.opacity, 0.2, 1.0);
    snprintf(css, sizeof css,
             ".wt-body { background-color: rgba(12,12,12,%.3f); "
             "border-radius: 0 0 8px 8px; }", a);
    gtk_css_provider_load_from_data(g.bgProvider, css, -1, nullptr);
}

// ---------------------------------------------------------------- menus

struct Profile {
    std::string name;
    std::string command;
    std::string icon;
};

static std::vector<Profile> profiles() {
    std::vector<Profile> v;
    v.push_back({"Default", shellPath(), "pwsh"});
    if (fs::exists("/bin/bash")) v.push_back({"Bash", "/bin/bash", "pwsh"});
    if (fs::exists("/bin/zsh")) v.push_back({"Zsh", "/bin/zsh", "pwsh"});
    if (fs::exists("/usr/bin/fish")) v.push_back({"Fish", "/usr/bin/fish", "pwsh"});
    v.push_back({"SSH", "", "ssh"});
    return v;
}

static std::string profileIcon(const std::string& icon) {
    std::string p = assetPath((icon + ".png").c_str());
    return fs::exists(p) ? p : std::string();
}

static GtkWidget* menuItem(const std::string& iconPath, const char* label, const char* accel) {
    GtkWidget* item = gtk_menu_item_new();
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    if (!iconPath.empty() && fs::exists(iconPath)) {
        GtkWidget* img = imageFromAsset(iconPath, 16);
        gtk_box_pack_start(GTK_BOX(box), img, FALSE, FALSE, 0);
    }
    GtkWidget* l = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_box_pack_start(GTK_BOX(box), l, TRUE, TRUE, 0);
    if (accel && *accel) {
        GtkWidget* a = gtk_label_new(accel);
        gtk_style_context_add_class(gtk_widget_get_style_context(a), "wt-accel");
        gtk_box_pack_start(GTK_BOX(box), a, FALSE, FALSE, 0);
    }
    gtk_container_add(GTK_CONTAINER(item), box);
    return item;
}

static GtkWidget* plainItem(const char* label, const char* accel) {
    return menuItem(std::string(), label, accel);
}

static gboolean destroyMenuIdle(gpointer data) {
    GtkWidget* m = GTK_WIDGET(data);
    gtk_widget_destroy(m);
    g_object_unref(m);
    return G_SOURCE_REMOVE;
}

// Destroy popup menus only after the current event (including the item's
// "activate" handler) has finished; destroying from "deactivate" synchronously
// eats the click and leaves GTK dispatching events to an unrealized widget.
static void attachMenuDestroy(GtkWidget* menu) {
    g_signal_connect(menu, "deactivate", G_CALLBACK(+[](GtkMenuShell* m, gpointer) {
        g_object_ref(m);
        g_idle_add(destroyMenuIdle, m);
    }), nullptr);
}

static void openSshDialog();

static void onDropdownClicked(GtkButton* b, gpointer) {
    GtkWidget* menu = gtk_menu_new();
    attachMenuDestroy(menu);
    auto profs = profiles();
    for (size_t i = 0; i < profs.size(); ++i) {
        const Profile& pr = profs[i];
        GtkWidget* item = menuItem(profileIcon(pr.icon), pr.name.c_str(), nullptr);
        g_signal_connect_swapped(item, "activate", G_CALLBACK(+[](int idx) {
            auto ps = profiles();
            if (idx < 0 || idx >= (int)ps.size()) return;
            const Profile& p = ps[idx];
            if (p.command.empty()) { openSshDialog(); return; }
            createTab(g.current ? g.current->cwd : g.initialCwd, {p.command}, -1, p.icon + ".png");
        }), GINT_TO_POINTER((int)i));
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    GtkWidget* newWin = plainItem("New window", "Ctrl+Shift+N");
    g_signal_connect_swapped(newWin, "activate", G_CALLBACK(+[]() { doAction("Terminal.OpenNewWindow"); }), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), newWin);
    GtkWidget* pal = plainItem("Command palette", "Ctrl+Shift+P");
    g_signal_connect_swapped(pal, "activate", G_CALLBACK(+[]() { doAction("Terminal.ToggleCommandPalette"); }), nullptr);
    GtkWidget* set = plainItem("Settings", "Ctrl+,");
    g_signal_connect_swapped(set, "activate", G_CALLBACK(+[]() { doAction("Terminal.OpenSettingsUI"); }), nullptr);
    GtkWidget* ab = plainItem("About", "");
    g_signal_connect_swapped(ab, "activate", G_CALLBACK(+[]() { doAction("Terminal.OpenAboutDialog"); }), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), pal);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), set);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), ab);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    GtkWidget* quit = plainItem("Close window", "Alt+F4");
    g_signal_connect_swapped(quit, "activate", G_CALLBACK(+[]() { doAction("Terminal.CloseWindow"); }), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), quit);
    gtk_widget_show_all(menu);
    gtk_menu_popup_at_widget(GTK_MENU(menu), GTK_WIDGET(b), GDK_GRAVITY_SOUTH_WEST,
                             GDK_GRAVITY_NORTH_WEST, nullptr);
}

static void popupContextMenu(GdkEvent* ev) {
    GtkWidget* menu = gtk_menu_new();
    attachMenuDestroy(menu);
    struct Item { const char* label; const char* accel; const char* action; };
    static const Item items[] = {
        {"Copy", "Ctrl+Shift+C", "Terminal.CopyToClipboard"},
        {"Paste", "Ctrl+Shift+V", "Terminal.PasteFromClipboard"},
        {"Select all", "Ctrl+Shift+A", "Terminal.SelectAll"},
        {nullptr, nullptr, nullptr},
        {"Split pane right", "Alt+Shift++", "Terminal.DuplicatePaneRight"},
        {"Split pane down", "Alt+Shift+-", "Terminal.DuplicatePaneDown"},
        {"Close pane", "Ctrl+Shift+W", "Terminal.ClosePane"},
        {"Toggle pane zoom", "", "Terminal.TogglePaneZoom"},
        {nullptr, nullptr, nullptr},
        {"Find", "Ctrl+Shift+F", "Terminal.FindText"},
        {"Clear buffer", "Ctrl+Shift+K", "Terminal.ClearBuffer"},
        {nullptr, nullptr, nullptr},
        {"Rename tab", "", "Terminal.RenameTab"},
        {"Duplicate tab", "Ctrl+Shift+D", "Terminal.DuplicateTab"},
        {"Close tab", "Ctrl+Shift+W", "Terminal.CloseTab"},
        {"Close other tabs", "", "Terminal.CloseOtherTabs"},
        {nullptr, nullptr, nullptr},
        {"New window", "Ctrl+Shift+N", "Terminal.OpenNewWindow"},
        {"Command palette", "Ctrl+Shift+P", "Terminal.ToggleCommandPalette"},
        {"Settings", "Ctrl+,", "Terminal.OpenSettingsUI"},
    };
    for (auto& it : items) {
        if (!it.label) { gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new()); continue; }
        GtkWidget* mi = plainItem(it.label, it.accel);
        g_signal_connect_swapped(mi, "activate", G_CALLBACK(+[](const char* id) { doAction(id); }),
                                 (gpointer)it.action);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
    }
    gtk_widget_show_all(menu);
    if (ev) gtk_menu_popup_at_pointer(GTK_MENU(menu), ev);
    else gtk_menu_popup_at_pointer(GTK_MENU(menu), nullptr);
}

static gboolean onVteButtonPress(GtkWidget* w, GdkEventButton* e, gpointer) {
    if (e->type == GDK_BUTTON_PRESS && e->button == 3) {
        Pane* p = (Pane*)g_object_get_data(G_OBJECT(w), "wt-pane");
        if (p && p->tab) {
            p->tab->focused = p;
            gtk_widget_grab_focus(w);
        }
        popupContextMenu((GdkEvent*)e);
        return TRUE;
    }
    return FALSE;
}

static void onVteCommit(VteTerminal* v, const char* text, guint size, gpointer) {
    if (!g.broadcast) return;
    Pane* p = (Pane*)g_object_get_data(G_OBJECT(v), "wt-pane");
    if (!p || !p->tab) return;
    std::vector<Layout*> leaves;
    leavesOf(p->tab->root, leaves);
    for (Layout* l : leaves) {
        if (l->pane == p) continue;
        vte_terminal_feed_child(l->pane->vte, text, size);
    }
}

// ---------------------------------------------------------------- palette

static Pane* currentPane() {
    return g.current ? g.current->focused : nullptr;
}

static void paletteFilter() {
    const char* text = gtk_entry_get_text(GTK_ENTRY(g.paletteEntry));
    std::string q = text ? text : "";
    std::transform(q.begin(), q.end(), q.begin(), ::tolower);
    GList* rows = gtk_container_get_children(GTK_CONTAINER(g.paletteList));
    bool first = true;
    for (GList* it = rows; it; it = it->next) {
        GtkWidget* row = GTK_WIDGET(it->data);
        const char* id = (const char*)g_object_get_data(G_OBJECT(row), "wt-action");
        const char* title = (const char*)g_object_get_data(G_OBJECT(row), "wt-title");
        std::string hay = std::string(id ? id : "") + " " + (title ? title : "");
        std::transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
        bool show = q.empty() || hay.find(q) != std::string::npos;
        gtk_widget_set_visible(row, show);
        if (show && first) {
            gtk_list_box_select_row(GTK_LIST_BOX(g.paletteList), GTK_LIST_BOX_ROW(row));
            first = false;
        }
    }
    g_list_free(rows);
}

static void paletteRunSelected() {
    GtkListBoxRow* row = gtk_list_box_get_selected_row(GTK_LIST_BOX(g.paletteList));
    if (!row) return;
    const char* id = (const char*)g_object_get_data(G_OBJECT(row), "wt-action");
    std::string action = id ? id : "";
    gtk_widget_hide(g.palette);
    if (g.modalDepth > 0) g.modalDepth--;
    if (!action.empty()) doAction(action);
}

static void buildPalette() {
    GtkWidget* w = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    g.palette = w;
    gtk_window_set_decorated(GTK_WINDOW(w), FALSE);
    gtk_widget_set_app_paintable(w, TRUE);
    GdkVisual* rgba = gdk_screen_get_rgba_visual(gtk_widget_get_screen(w));
    if (rgba) gtk_widget_set_visual(w, rgba);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "wt-palette-window");
    gtk_window_set_transient_for(GTK_WINDOW(w), GTK_WINDOW(g.window));
    gtk_window_set_position(GTK_WINDOW(w), GTK_WIN_POS_CENTER_ON_PARENT);
    gtk_window_set_default_size(GTK_WINDOW(w), 680, 480);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(w), TRUE);
    gtk_window_set_type_hint(GTK_WINDOW(w), GDK_WINDOW_TYPE_HINT_DIALOG);

    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "wt-palette");
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);

    GtkWidget* entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Type a command");
    g.paletteEntry = entry;
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);

    GtkWidget* scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget* list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), TRUE);
    g.paletteList = list;
    gtk_container_add(GTK_CONTAINER(scroll), list);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(w), box);

    for (int i = 0; i < kWtActionCount; ++i) {
        const WtAction& a = kWtActions[i];
        GtkWidget* row = gtk_list_box_row_new();
        GtkWidget* rb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        GtkWidget* title = gtk_label_new(a.title);
        gtk_label_set_xalign(GTK_LABEL(title), 0);
        gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start(GTK_BOX(rb), title, TRUE, TRUE, 0);
        if (a.keys && *a.keys) {
            GtkWidget* keys = gtk_label_new(a.keys);
            gtk_style_context_add_class(gtk_widget_get_style_context(keys), "wt-accel");
            gtk_box_pack_start(GTK_BOX(rb), keys, FALSE, FALSE, 0);
        }
        gtk_container_add(GTK_CONTAINER(row), rb);
        g_object_set_data_full(G_OBJECT(row), "wt-action", g_strdup(a.id), g_free);
        g_object_set_data_full(G_OBJECT(row), "wt-title", g_strdup(a.title), g_free);
        gtk_list_box_insert(GTK_LIST_BOX(list), row, -1);
    }

    g_signal_connect(entry, "changed", G_CALLBACK(+[]() { paletteFilter(); }), nullptr);
    g_signal_connect(entry, "activate", G_CALLBACK(+[]() { paletteRunSelected(); }), nullptr);
    g_signal_connect(list, "row-activated", G_CALLBACK(+[](GtkListBox*, GtkListBoxRow*) {
        paletteRunSelected();
    }), nullptr);
    g_signal_connect(w, "key-press-event", G_CALLBACK(+[](GtkWidget*, GdkEventKey* e, gpointer) -> gboolean {
        if (e->keyval == GDK_KEY_Escape) {
            gtk_widget_hide(g.palette);
            if (g.modalDepth > 0) g.modalDepth--;
            return TRUE;
        }
        return FALSE;
    }), nullptr);
    g_signal_connect_swapped(w, "focus-out-event", G_CALLBACK(+[](GtkWidget* self, GdkEvent*) -> gboolean {
        gtk_widget_hide(self);
        if (g.modalDepth > 0) g.modalDepth--;
        return FALSE;
    }), w);
    gtk_widget_show_all(box);
}

static void showPalette() {
    if (!g.palette) buildPalette();
    gtk_entry_set_text(GTK_ENTRY(g.paletteEntry), "");
    paletteFilter();
    g.modalDepth++;
    gtk_window_set_position(GTK_WINDOW(g.palette), GTK_WIN_POS_CENTER_ON_PARENT);
    gtk_widget_show_all(g.palette);
    gtk_window_present(GTK_WINDOW(g.palette));
    gtk_widget_grab_focus(g.paletteEntry);
}

// ---------------------------------------------------------------- settings

static void showSettings() {
    if (g.settingsDlg) {
        gtk_window_present(GTK_WINDOW(g.settingsDlg));
        return;
    }
    GtkWidget* dlg = gtk_dialog_new_with_buttons("Settings", GTK_WINDOW(g.window),
                                                 (GtkDialogFlags)(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                                                 "_Close", GTK_RESPONSE_CLOSE,
                                                 "_Apply", GTK_RESPONSE_APPLY, nullptr);
    g.settingsDlg = dlg;
    gtk_window_set_default_size(GTK_WINDOW(dlg), 460, 380);
    GtkWidget* area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget* grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 14);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 14);
    gtk_box_pack_start(GTK_BOX(area), grid, TRUE, TRUE, 0);

    auto addLabel = [&](const char* text, int row) {
        GtkWidget* l = gtk_label_new(text);
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    };

    addLabel("Color scheme", 0);
    GtkWidget* combo = gtk_combo_box_text_new();
    int active = 0;
    for (int i = 0; i < kWtSchemeCount; ++i) {
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), kWtSchemes[i].name);
        if (g.settings.scheme == kWtSchemes[i].name) active = i;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), active);
    gtk_grid_attach(GTK_GRID(grid), combo, 1, 0, 1, 1);

    addLabel("Font", 1);
    char fontBuf[256];
    snprintf(fontBuf, sizeof fontBuf, "%s %d", g.settings.font.c_str(), g.settings.fontSize);
    GtkWidget* fontBtn = gtk_font_button_new_with_font(fontBuf);
    gtk_font_button_set_use_font(GTK_FONT_BUTTON(fontBtn), TRUE);
    gtk_grid_attach(GTK_GRID(grid), fontBtn, 1, 1, 1, 1);

    addLabel("Opacity", 2);
    GtkWidget* scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.3, 1.0, 0.05);
    gtk_scale_set_digits(GTK_SCALE(scale), 2);
    gtk_range_set_value(GTK_RANGE(scale), g.settings.opacity);
    gtk_grid_attach(GTK_GRID(grid), scale, 1, 2, 1, 1);

    addLabel("Padding", 3);
    GtkWidget* spin = gtk_spin_button_new_with_range(0, 32, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), g.settings.padding);
    gtk_grid_attach(GTK_GRID(grid), spin, 1, 3, 1, 1);

    GtkWidget* hint = gtk_label_new("Appearance applies to all open tabs. "
                                    "Settings are saved to ~/.config/wterminal/settings.json");
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_widget_set_sensitive(hint, FALSE);
    gtk_grid_attach(GTK_GRID(grid), hint, 0, 4, 2, 1);

    gtk_widget_show_all(area);
    g.modalDepth++;
    while (true) {
        gint resp = gtk_dialog_run(GTK_DIALOG(dlg));
        if (resp != GTK_RESPONSE_APPLY) break;
        gchar* scheme = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(combo));
        if (scheme) {
            g.settings.scheme = scheme;
            g_free(scheme);
        }
        gchar* font = gtk_font_chooser_get_font(GTK_FONT_CHOOSER(fontBtn));
        if (font && *font) {
            std::string f = font;
            size_t sp = f.rfind(' ');
            if (sp != std::string::npos) {
                int size = std::atoi(f.c_str() + sp + 1);
                if (size > 0) g.settings.fontSize = size;
                g.settings.font = f.substr(0, sp);
            }
            g_free(font);
        }
        g.settings.opacity = gtk_range_get_value(GTK_RANGE(scale));
        g.settings.padding = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin));
        saveSettings();
        applyAppearanceToAll();
        showToast("Settings applied");
    }
    if (g.modalDepth > 0) g.modalDepth--;
    gtk_widget_destroy(dlg);
    g.settingsDlg = nullptr;
}

// ---------------------------------------------------------------- dialogs

static void showAbout() {
    GdkPixbuf* logo = nullptr;
    std::string p = assetPath("terminal.png");
    if (fs::exists(p)) logo = gdk_pixbuf_new_from_file_at_scale(p.c_str(), 96, 96, TRUE, nullptr);
    gtk_show_about_dialog(GTK_WINDOW(g.window),
                          "program-name", "WTerminal",
                          "version", kVersion,
                          "comments", "A Linux terminal with a Windows 11-inspired interface, "
                                      "built with GTK and VTE.",
                          "logo", logo,
                          "license-type", GTK_LICENSE_MIT_X11,
                          nullptr);
    if (logo) g_object_unref(logo);
}

static void openSshDialog() {
    GtkWidget* dlg = gtk_dialog_new_with_buttons("SSH", GTK_WINDOW(g.window),
                                                 (GtkDialogFlags)(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                                                 "_Cancel", GTK_RESPONSE_CANCEL,
                                                 "_Connect", GTK_RESPONSE_OK, nullptr);
    GtkWidget* area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget* entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "user@host");
    gtk_container_set_border_width(GTK_CONTAINER(area), 12);
    gtk_box_pack_start(GTK_BOX(area), entry, FALSE, FALSE, 0);
    gtk_widget_show_all(area);
    g.modalDepth++;
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_OK) {
        const char* host = gtk_entry_get_text(GTK_ENTRY(entry));
        if (host && *host)
            createTab(g.initialCwd, {"/usr/bin/ssh", std::string(host)}, -1, "ssh.png");
    }
    if (g.modalDepth > 0) g.modalDepth--;
    gtk_widget_destroy(dlg);
}

static void renameTabDialog() {
    if (!g.current) return;
    GtkWidget* dlg = gtk_dialog_new_with_buttons("Rename Tab", GTK_WINDOW(g.window),
                                                 (GtkDialogFlags)(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                                                 "_Cancel", GTK_RESPONSE_CANCEL,
                                                 "_Rename", GTK_RESPONSE_OK, nullptr);
    GtkWidget* area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget* entry = gtk_entry_new();
    const char* cur = gtk_label_get_text(GTK_LABEL(g.current->label));
    gtk_entry_set_text(GTK_ENTRY(entry), cur);
    gtk_container_set_border_width(GTK_CONTAINER(area), 12);
    gtk_box_pack_start(GTK_BOX(area), entry, FALSE, FALSE, 0);
    gtk_widget_show_all(area);
    g.modalDepth++;
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_OK) {
        const char* name = gtk_entry_get_text(GTK_ENTRY(entry));
        if (name && *name) {
            g.current->title = name;
            gtk_label_set_text(GTK_LABEL(g.current->label), name);
        }
    }
    if (g.modalDepth > 0) g.modalDepth--;
    gtk_widget_destroy(dlg);
}

static void setTabColor(Tab* t, const char* color) {
    GtkStyleContext* ctx = gtk_widget_get_style_context(t->btn);
    GtkCssProvider* p = (GtkCssProvider*)g_object_get_data(G_OBJECT(t->btn), "wt-color-provider");
    if (!p) {
        p = gtk_css_provider_new();
        g_object_set_data_full(G_OBJECT(t->btn), "wt-color-provider", p, g_object_unref);
        gtk_style_context_add_provider(ctx, GTK_STYLE_PROVIDER(p),
                                       GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    }
    char css[256];
    if (color && *color)
        snprintf(css, sizeof css, "button.wt-tab:checked { background-color: %s; }", color);
    else
        snprintf(css, sizeof css, "button.wt-tab:checked { background-color: #2D2D2D; }");
    gtk_css_provider_load_from_data(p, css, -1, nullptr);
    t->color = color ? color : "";
}

static void showTabColorPicker(GtkWidget* anchor) {
    static const char* colors[] = {"#C42B1C", "#F7A51D", "#13A10E", "#3B78FF", "#881798", "#3A96DD", nullptr};
    GtkWidget* menu = gtk_menu_new();
    attachMenuDestroy(menu);
    for (int i = 0; colors[i]; ++i) {
        GtkWidget* item = gtk_menu_item_new();
        GtkWidget* swatch = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget* dot = gtk_label_new("  ");
        GdkRGBA c;
        gdk_rgba_parse(&c, colors[i]);
        char css[128];
        snprintf(css, sizeof css, "* { background-color: %s; border-radius: 3px; }", colors[i]);
        GtkCssProvider* p = gtk_css_provider_new();
        gtk_css_provider_load_from_data(p, css, -1, nullptr);
        gtk_style_context_add_provider(gtk_widget_get_style_context(dot), GTK_STYLE_PROVIDER(p),
                                       GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        g_object_unref(p);
        gtk_box_pack_start(GTK_BOX(swatch), dot, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(item), swatch);
        const char* col = colors[i];
        g_signal_connect_swapped(item, "activate", G_CALLBACK(+[](const char* c) {
            if (g.current) setTabColor(g.current, c);
        }), (gpointer)col);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    GtkWidget* reset = plainItem("Reset", "");
    g_signal_connect_swapped(reset, "activate", G_CALLBACK(+[]() {
        if (g.current) setTabColor(g.current, "");
    }), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), reset);
    gtk_widget_show_all(menu);
    if (anchor) gtk_menu_popup_at_widget(GTK_MENU(menu), anchor, GDK_GRAVITY_SOUTH_WEST,
                                         GDK_GRAVITY_NORTH_WEST, nullptr);
    else gtk_menu_popup_at_pointer(GTK_MENU(menu), nullptr);
}

static void exportBuffer() {
    Pane* p = currentPane();
    if (!p) return;
    GtkWidget* dlg = gtk_file_chooser_dialog_new("Export buffer", GTK_WINDOW(g.window),
                                                 GTK_FILE_CHOOSER_ACTION_SAVE,
                                                 "_Cancel", GTK_RESPONSE_CANCEL,
                                                 "_Save", GTK_RESPONSE_ACCEPT, nullptr);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), "terminal-buffer.txt");
    g.modalDepth++;
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char* path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        gsize len = 0;
        char* text = vte_terminal_get_text_selected_full(p->vte, VTE_FORMAT_TEXT, &len);
        if (!text) text = vte_terminal_get_text_format(p->vte, VTE_FORMAT_TEXT);
        if (text) len = strlen(text);
        if (path && text) {
            std::ofstream out(path);
            out.write(text, (std::streamsize)len);
            showToast("Buffer exported to %s", path);
        }
        g_free(text);
        g_free(path);
    }
    if (g.modalDepth > 0) g.modalDepth--;
    gtk_widget_destroy(dlg);
}

static void openCwd() {
    Pane* p = currentPane();
    if (!p) return;
    gchar* uri = nullptr;
    g_object_get(p->vte, "current-directory-uri", &uri, nullptr);
    if (uri && *uri) {
        std::string cmd = "xdg-open '" + std::string(uri) + "' >/dev/null 2>&1 &";
        (void)std::system(cmd.c_str());
    }
    g_free(uri);
}

static void searchWeb() {
    Pane* p = currentPane();
    if (!p) return;
    std::string q;
    if (vte_terminal_get_has_selection(p->vte)) {
        gsize len = 0;
        char* sel = vte_terminal_get_text_selected_full(p->vte, VTE_FORMAT_TEXT, &len);
        if (sel) {
            q = sel;
            g_free(sel);
        }
    }
    std::string url = "https://www.google.com/search?q=";
    for (char c : q) {
        if (c == ' ') url += "%20";
        else if (isalnum((unsigned char)c)) url += c;
        else {
            char buf[8];
            snprintf(buf, sizeof buf, "%%%02X", (unsigned char)c);
            url += buf;
        }
    }
    std::string cmd = "xdg-open '" + url + "' >/dev/null 2>&1 &";
    (void)std::system(cmd.c_str());
}

// ---------------------------------------------------------------- actions

static void scrollBy(Pane* p, double pages) {
    GtkAdjustment* a = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(p->vte));
    if (!a) return;
    double v = gtk_adjustment_get_value(a);
    double ps = gtk_adjustment_get_page_size(a);
    double upper = gtk_adjustment_get_upper(a);
    double maxv = std::max(0.0, upper - ps);
    gtk_adjustment_set_value(a, std::clamp(v + pages * ps, 0.0, maxv));
}

static void scrollEdge(Pane* p, bool bottom) {
    GtkAdjustment* a = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(p->vte));
    if (!a) return;
    double ps = gtk_adjustment_get_page_size(a);
    double upper = gtk_adjustment_get_upper(a);
    gtk_adjustment_set_value(a, bottom ? std::max(0.0, upper - ps) : 0.0);
}

static void changeFontSize(int delta) {
    int n = std::clamp(g.settings.fontSize + delta, 4, 72);
    if (n == g.settings.fontSize) return;
    g.settings.fontSize = n;
    applyAppearanceToAll();
    saveSettings();
    showToast("Font size: %d", n);
}

static void moveTabBy(Tab* t, int delta) {
    auto it = std::find(g.tabs.begin(), g.tabs.end(), t);
    if (it == g.tabs.end()) return;
    int i = (int)(it - g.tabs.begin());
    int j = i + delta;
    if (j < 0 || j >= (int)g.tabs.size()) return;
    std::swap(g.tabs[i], g.tabs[j]);
    gtk_box_reorder_child(GTK_BOX(g.tabsBox), t->btn, j);
}

static void toggleFullscreen() {
    if (g.fullscreen) {
        gtk_window_unfullscreen(GTK_WINDOW(g.window));
        g.fullscreen = false;
    } else {
        gtk_window_fullscreen(GTK_WINDOW(g.window));
        g.fullscreen = true;
    }
}

static void toggleAlwaysOnTop() {
    g.alwaysOnTop = !g.alwaysOnTop;
    gtk_window_set_keep_above(GTK_WINDOW(g.window), g.alwaysOnTop);
    showToast(g.alwaysOnTop ? "Always on top: on" : "Always on top: off");
}

static void toggleFocusMode() {
    g.focusMode = !g.focusMode;
    if (g.focusMode) {
        gtk_widget_hide(g.tabsBox);
        gtk_widget_hide(g.newTabBtn);
        gtk_widget_hide(g.dropdownBtn);
        showToast("Focus mode: on");
    } else {
        gtk_widget_show(g.tabsBox);
        gtk_widget_show(g.newTabBtn);
        gtk_widget_show(g.dropdownBtn);
        showToast("Focus mode: off");
    }
}

static void toggleReadOnly(bool forceOn, bool forceOff) {
    Pane* p = currentPane();
    if (!p) return;
    if (forceOn) p->readOnly = true;
    else if (forceOff) p->readOnly = false;
    else p->readOnly = !p->readOnly;
    vte_terminal_set_input_enabled(p->vte, !p->readOnly);
    showToast(p->readOnly ? "Read-only mode: on" : "Read-only mode: off");
}

static void closeOtherTabs() {
    if (!g.current) return;
    Tab* keep = g.current;
    std::vector<Tab*> others;
    for (Tab* t : g.tabs) if (t != keep) others.push_back(t);
    for (Tab* t : others) closeTab(t);
}

static void closeTabsAfter() {
    if (!g.current) return;
    auto it = std::find(g.tabs.begin(), g.tabs.end(), g.current);
    if (it == g.tabs.end()) return;
    std::vector<Tab*> after(it + 1, g.tabs.end());
    for (Tab* t : after) closeTab(t);
}

static void openPath(const std::string& path) {
    std::string cmd = "xdg-open '" + path + "' >/dev/null 2>&1 &";
    (void)std::system(cmd.c_str());
}

static void newWindow() {
    std::string cwd = g.current ? g.current->cwd : g.initialCwd;
    std::vector<char*> argv;
    argv.push_back(g_strdup(g.selfPath.c_str()));
    argv.push_back(g_strdup("--working-directory"));
    argv.push_back(g_strdup(cwd.c_str()));
    argv.push_back(nullptr);
    GError* err = nullptr;
    g_spawn_async(nullptr, argv.data(), nullptr, (GSpawnFlags)G_SPAWN_DEFAULT, nullptr, nullptr, nullptr, &err);
    if (err) {
        showToast("Could not open new window: %s", err->message);
        g_error_free(err);
    }
    for (char* s : argv) g_free(s);
}

// Place each new window at a small down-right step from the previous one so
// that opening another terminal does not hide the existing windows.
static void cascadeWindow(GtkWidget* win) {
    if (g.maximized || g.fullscreen) return;
    GdkDisplay* disp = gdk_display_get_default();
    if (!disp) return;
    GdkWindow* gw = gtk_widget_get_window(win);
    GdkMonitor* mon = gw ? gdk_display_get_monitor_at_window(disp, gw) : nullptr;
    if (!mon) mon = gdk_display_get_primary_monitor(disp);
    if (!mon) mon = gdk_display_get_monitor(disp, 0);
    if (!mon) return;
    GdkRectangle wa;
    gdk_monitor_get_workarea(mon, &wa);
    int w = 0, h = 0;
    gtk_window_get_size(GTK_WINDOW(win), &w, &h);

    std::string dir = std::string(g_get_user_config_dir()) + "/wterminal";
    std::string path = dir + "/cascade";
    int step = 0;
    {
        std::ifstream in(path);
        if (in) in >> step;
    }
    if (step < 0 || step > 3) step = 0;

    int x = wa.x + 40 + step * 56;
    int y = wa.y + 40 + step * 42;
    int maxX = wa.x + std::max(0, wa.width - w);
    int maxY = wa.y + std::max(0, wa.height - h);
    x = std::clamp(x, wa.x, maxX);
    y = std::clamp(y, wa.y, maxY);
    gtk_window_move(GTK_WINDOW(win), x, y);

    fs::create_directories(dir);
    std::ofstream out(path);
    out << (step + 1) % 4 << "\n";
}

static void doAction(const std::string& id) {
    Pane* p = currentPane();
    Tab* t = g.current;

    if (id == "Terminal.CloseWindow" || id == "Terminal.Quit") { gtk_widget_destroy(g.window); return; }
    if (id == "Terminal.ToggleFullscreen") { toggleFullscreen(); return; }
    if (id == "Terminal.OpenNewTabDropdown") { onDropdownClicked(GTK_BUTTON(g.dropdownBtn), nullptr); return; }
    if (id == "Terminal.OpenSettingsUI") { showSettings(); return; }
    if (id == "Terminal.OpenSettingsFile") { saveSettings(); openPath(configPath()); return; }
    if (id == "Terminal.OpenDefaultSettingsFile") {
        std::string d = assetPath("defaults.json");
        if (fs::exists(d)) openPath(d); else showToast("defaults.json not bundled");
        return;
    }
    if (id == "Terminal.OpenSettingsDirectory") { openPath(fs::path(configPath()).parent_path().string()); return; }
    if (id == "Terminal.FindText") {
        if (t) {
            gtk_revealer_set_reveal_child(GTK_REVEALER(t->searchRevealer), TRUE);
            gtk_widget_grab_focus(t->searchEntry);
        }
        return;
    }
    if (id == "Terminal.FindNextMatch") { if (p) vte_terminal_search_find_next(p->vte); return; }
    if (id == "Terminal.FindPrevMatch") { if (p) vte_terminal_search_find_previous(p->vte); return; }
    if (id == "Terminal.ToggleCommandPalette") { showPalette(); return; }
    if (id == "Terminal.QuakeMode") { toggleAlwaysOnTop(); gtk_window_present(GTK_WINDOW(g.window)); return; }
    if (id == "Terminal.OpenSystemMenu") { popupContextMenu(nullptr); return; }
    if (id == "Terminal.Suggestions") { showToast("Suggestions are not available on Linux"); return; }
    if (id == "Terminal.OpenNewTab") { createTab(t ? t->cwd : g.initialCwd, {}); return; }
    if (id == "Terminal.OpenNewWindow") { newWindow(); return; }
    if (id.rfind("Terminal.OpenNewTabProfile", 0) == 0) {
        int n = std::atoi(id.c_str() + strlen("Terminal.OpenNewTabProfile"));
        auto pr = profiles();
        if (n >= 0 && n < (int)pr.size()) {
            if (pr[n].command.empty()) openSshDialog();
            else createTab(t ? t->cwd : g.initialCwd, {pr[n].command}, -1, pr[n].icon + ".png");
        }
        return;
    }
    if (id == "Terminal.DuplicateTab") {
        if (t) {
            auto it = std::find(g.tabs.begin(), g.tabs.end(), t);
            int idx = it == g.tabs.end() ? -1 : (int)(it - g.tabs.begin()) + 1;
            createTab(t->cwd, {}, idx, t->icon);
        }
        return;
    }
    if (id == "Terminal.NextTab") {
        if (g.tabs.size() > 1) {
            auto it = std::find(g.tabs.begin(), g.tabs.end(), t);
            size_t i = (it - g.tabs.begin() + 1) % g.tabs.size();
            selectTab(g.tabs[i]);
        }
        return;
    }
    if (id == "Terminal.PrevTab") {
        if (g.tabs.size() > 1) {
            auto it = std::find(g.tabs.begin(), g.tabs.end(), t);
            size_t i = (it - g.tabs.begin() + g.tabs.size() - 1) % g.tabs.size();
            selectTab(g.tabs[i]);
        }
        return;
    }
    if (id == "Terminal.SwitchToLastTab") {
        if (!g.tabs.empty()) selectTab(g.tabs.back());
        return;
    }
    if (id.rfind("Terminal.SwitchToTab", 0) == 0) {
        int n = std::atoi(id.c_str() + strlen("Terminal.SwitchToTab"));
        if (n >= 0 && n < (int)g.tabs.size()) selectTab(g.tabs[n]);
        return;
    }
    if (id == "Terminal.ClosePane") { if (t && p) closePane(t, p); return; }
    if (id == "Terminal.CloseTab") { if (t) closeTab(t); return; }
    if (id.rfind("Terminal.CloseTabAtIndex", 0) == 0) { if (t) closeTab(t); return; }
    if (id == "Terminal.DuplicatePaneDown") { if (t) splitFocused(t, GTK_ORIENTATION_VERTICAL, true); return; }
    if (id == "Terminal.DuplicatePaneRight") { if (t) splitFocused(t, GTK_ORIENTATION_HORIZONTAL, true); return; }
    if (id == "Terminal.DuplicatePaneAuto") {
        if (t) splitFocused(t, GTK_ORIENTATION_HORIZONTAL, true);
        return;
    }
    if (id == "Terminal.SplitPaneDown") { if (t) splitFocused(t, GTK_ORIENTATION_VERTICAL, false); return; }
    if (id == "Terminal.SplitPaneUp") { if (t) splitFocused(t, GTK_ORIENTATION_VERTICAL, false); return; }
    if (id == "Terminal.SplitPaneRight") { if (t) splitFocused(t, GTK_ORIENTATION_HORIZONTAL, false); return; }
    if (id == "Terminal.SplitPaneLeft") { if (t) splitFocused(t, GTK_ORIENTATION_HORIZONTAL, false); return; }
    if (id == "Terminal.ResizePaneDown") { if (t) resizeFocused(t, "down"); return; }
    if (id == "Terminal.ResizePaneUp") { if (t) resizeFocused(t, "up"); return; }
    if (id == "Terminal.ResizePaneLeft") { if (t) resizeFocused(t, "left"); return; }
    if (id == "Terminal.ResizePaneRight") { if (t) resizeFocused(t, "right"); return; }
    if (id == "Terminal.MoveFocusDown") { if (t) focusDirection(t, "down"); return; }
    if (id == "Terminal.MoveFocusUp") { if (t) focusDirection(t, "up"); return; }
    if (id == "Terminal.MoveFocusLeft") { if (t) focusDirection(t, "left"); return; }
    if (id == "Terminal.MoveFocusRight") { if (t) focusDirection(t, "right"); return; }
    if (id == "Terminal.MoveFocusPrevious") { if (t) focusDirection(t, "previous"); return; }
    if (id == "Terminal.MoveFocusPreviousInOrder" || id == "Terminal.MoveFocusNextInOrder" ||
        id == "Terminal.MoveFocusFirst" || id == "Terminal.MoveFocusParent" ||
        id == "Terminal.MoveFocusChild") {
        if (t) {
            std::vector<Layout*> leaves;
            leavesOf(t->root, leaves);
            if (!leaves.empty()) {
                Pane* target = leaves.front()->pane;
                if (id == "Terminal.MoveFocusNextInOrder") {
                    for (size_t i = 0; i < leaves.size(); ++i)
                        if (leaves[i]->pane == t->focused)
                            target = leaves[(i + 1) % leaves.size()]->pane;
                }
                t->focused = target;
                gtk_widget_grab_focus(GTK_WIDGET(target->vte));
            }
        }
        return;
    }
    if (id == "Terminal.CopyToClipboard") { if (p) vte_terminal_copy_clipboard_format(p->vte, VTE_FORMAT_TEXT); return; }
    if (id == "Terminal.PasteFromClipboard") { if (p) vte_terminal_paste_clipboard(p->vte); return; }
    if (id == "Terminal.SelectAll") { if (p) vte_terminal_select_all(p->vte); return; }
    if (id == "Terminal.ToggleMarkMode") { showToast("Mark mode is not available on Linux"); return; }
    if (id == "Terminal.ShowContextMenu") { popupContextMenu(nullptr); return; }
    if (id == "Terminal.ScrollDown") { if (p) scrollBy(p, 0.1); return; }
    if (id == "Terminal.ScrollUp") { if (p) scrollBy(p, -0.1); return; }
    if (id == "Terminal.ScrollDownPage") { if (p) scrollBy(p, 1.0); return; }
    if (id == "Terminal.ScrollUpPage") { if (p) scrollBy(p, -1.0); return; }
    if (id == "Terminal.ScrollToTop") { if (p) scrollEdge(p, false); return; }
    if (id == "Terminal.ScrollToBottom") { if (p) scrollEdge(p, true); return; }
    if (id == "Terminal.ClearBuffer") { if (p) { vte_terminal_reset(p->vte, TRUE, TRUE); showToast("Buffer cleared"); } return; }
    if (id == "Terminal.IncreaseFontSize") { changeFontSize(1); return; }
    if (id == "Terminal.DecreaseFontSize") { changeFontSize(-1); return; }
    if (id == "Terminal.ResetFontSize") { g.settings.fontSize = 12; applyAppearanceToAll(); saveSettings(); showToast("Font size reset"); return; }
    if (id == "Terminal.ToggleFocusMode") { toggleFocusMode(); return; }
    if (id == "Terminal.ToggleAlwaysOnTop") { toggleAlwaysOnTop(); return; }
    if (id == "Terminal.ToggleShaderEffects") { showToast("Shader effects are not available on Linux"); return; }
    if (id == "Terminal.OpenTabColorPicker") { if (t) showTabColorPicker(t->btn); return; }
    if (id == "Terminal.RenameTab" || id == "Terminal.OpenTabRenamer") { renameTabDialog(); return; }
    if (id == "Terminal.IdentifyWindow") {
        showToast("%s - %zu tab(s)", gtk_window_get_title(GTK_WINDOW(g.window)), g.tabs.size());
        return;
    }
    if (id == "Terminal.OpenWindowRenamer") { renameTabDialog(); return; }
    if (id == "Terminal.RestoreLastClosed") {
        if (g.hasClosedTab) createTab(g.closedCwd, {});
        else showToast("No recently closed tab");
        return;
    }
    if (id == "Terminal.OpenAboutDialog") { showAbout(); return; }
    if (id == "Terminal.OpenCWD") { openCwd(); return; }
    if (id == "Terminal.CloseOtherTabs") { closeOtherTabs(); return; }
    if (id == "Terminal.CloseTabsAfter") { closeTabsAfter(); return; }
    if (id == "Terminal.MoveTabForward") { if (t) moveTabBy(t, 1); return; }
    if (id == "Terminal.MoveTabBackward") { if (t) moveTabBy(t, -1); return; }
    if (id == "Terminal.MoveTabToNewWindow") { newWindow(); return; }
    if (id == "Terminal.CloseOtherPanes") {
        if (t) {
            std::vector<Layout*> leaves;
            leavesOf(t->root, leaves);
            Pane* keep = t->focused;
            for (Layout* l : leaves) if (l->pane != keep) closePane(t, l->pane);
        }
        return;
    }
    if (id == "Terminal.SwapPaneDown") { if (t) swapFocused(t, "down"); return; }
    if (id == "Terminal.SwapPaneUp") { if (t) swapFocused(t, "up"); return; }
    if (id == "Terminal.SwapPaneLeft") { if (t) swapFocused(t, "left"); return; }
    if (id == "Terminal.SwapPaneRight") { if (t) swapFocused(t, "right"); return; }
    if (id == "Terminal.SwapPanePrevious" || id == "Terminal.SwapPanePreviousInOrder" ||
        id == "Terminal.SwapPaneNextInOrder" || id == "Terminal.SwapPaneFirst") {
        if (t) swapFocused(t, "previous");
        return;
    }
    if (id == "Terminal.ToggleBroadcastInput") {
        g.broadcast = !g.broadcast;
        showToast(g.broadcast ? "Broadcast input: on" : "Broadcast input: off");
        return;
    }
    if (id == "Terminal.TogglePaneZoom") { if (t) toggleZoom(t); return; }
    if (id == "Terminal.ToggleSplitOrientation") {
        if (t && p && p->layout && p->layout->parent) {
            Layout* sp = p->layout->parent;
            GtkOrientation o = sp->orient == GTK_ORIENTATION_HORIZONTAL
                                   ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL;
            gtk_orientable_set_orientation(GTK_ORIENTABLE(sp->paned), o);
            sp->orient = o;
            showToast("Split orientation changed");
        }
        return;
    }
    if (id == "Terminal.ToggleReadOnlyMode") { toggleReadOnly(false, false); return; }
    if (id == "Terminal.EnableReadOnlyMode") { toggleReadOnly(true, false); return; }
    if (id == "Terminal.DisableReadOnlyMode") { toggleReadOnly(false, true); return; }
    if (id == "Terminal.RestartConnection") { if (p) spawnInPane(p, t ? t->cwd : g.initialCwd, {}); return; }
    if (id == "Terminal.ExportBuffer") { exportBuffer(); return; }
    if (id == "Terminal.SearchWeb") { searchWeb(); return; }
    if (id.rfind("Terminal.MovePaneToTab", 0) == 0 || id == "Terminal.MovePaneToNewWindow") {
        showToast("Moving panes between tabs is not available on Linux");
        return;
    }
    if (id == "Terminal.OpenSnippetsPane" || id == "Terminal.OpenTasks" ||
        id == "Terminal.QuickFix" || id == "Terminal.ToggleBlockSelection" ||
        id == "Terminal.SwitchSelectionEndpoint" || id == "Terminal.ExpandSelectionToWord") {
        showToast("Action not available on Linux");
        return;
    }
    showToast("Action not available: %s", id.c_str());
}

// ---------------------------------------------------------------- keys

struct Bind {
    guint keyval;
    guint mods;
    std::string id;
};

static std::vector<Bind> g_binds;

static guint keyvalFor(const std::string& k) {
    if (k == "space") return GDK_KEY_space;
    if (k == "enter") return GDK_KEY_Return;
    if (k == "tab") return GDK_KEY_Tab;
    if (k == "pgup") return GDK_KEY_Page_Up;
    if (k == "pgdn") return GDK_KEY_Page_Down;
    if (k == "home") return GDK_KEY_Home;
    if (k == "end") return GDK_KEY_End;
    if (k == "insert") return GDK_KEY_Insert;
    if (k == "menu") return GDK_KEY_Menu;
    if (k == "minus") return GDK_KEY_minus;
    if (k == "plus") return GDK_KEY_plus;
    if (k == "period") return GDK_KEY_period;
    if (k == "comma") return GDK_KEY_comma;
    if (k == "equal") return GDK_KEY_equal;
    if (k == "numpad_plus") return GDK_KEY_KP_Add;
    if (k == "numpad_minus") return GDK_KEY_KP_Subtract;
    if (k == "numpad_0") return GDK_KEY_KP_0;
    if (k == "up") return GDK_KEY_Up;
    if (k == "down") return GDK_KEY_Down;
    if (k == "left") return GDK_KEY_Left;
    if (k == "right") return GDK_KEY_Right;
    if (k.size() >= 2 && k[0] == 'f' && isdigit((unsigned char)k[1])) {
        int n = std::atoi(k.c_str() + 1);
        if (n >= 1 && n <= 24) return GDK_KEY_F1 + (n - 1);
    }
    if (k.size() == 1) return gdk_unicode_to_keyval((guint)k[0]);
    return gdk_keyval_from_name(k.c_str());
}

static void buildBinds() {
    g_binds.clear();
    for (int i = 0; i < kWtKeyCount; ++i) {
        std::string keys = kWtKeys[i].keys;
        if (keys.find("sc(") != std::string::npos) continue;
        guint mods = 0;
        guint keyval = 0;
        std::stringstream ss(keys);
        std::string part;
        while (std::getline(ss, part, '+')) {
            std::transform(part.begin(), part.end(), part.begin(), ::tolower);
            if (part == "ctrl") mods |= GDK_CONTROL_MASK;
            else if (part == "shift") mods |= GDK_SHIFT_MASK;
            else if (part == "alt") mods |= GDK_MOD1_MASK;
            else if (part == "win") mods |= GDK_SUPER_MASK;
            else if (!part.empty()) keyval = keyvalFor(part);
        }
        if (!keyval) continue;
        if (keyval == GDK_KEY_Return && mods == 0) continue;
        g_binds.push_back({keyval, mods, kWtKeys[i].id});
    }
}

static bool bindMatches(GdkEventKey* ev, const Bind& b) {
    guint state = ev->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK);
    if (state != b.mods) return false;
    guint kv = ev->keyval;
    if (kv == b.keyval) return true;
    if (gdk_keyval_to_lower(kv) == gdk_keyval_to_lower(b.keyval)) return true;
    if (b.keyval == GDK_KEY_plus && (kv == GDK_KEY_equal || kv == GDK_KEY_KP_Add)) return true;
    if (b.keyval == GDK_KEY_minus && kv == GDK_KEY_KP_Subtract) return true;
    if (b.keyval == GDK_KEY_0 && kv == GDK_KEY_KP_0) return true;
    return false;
}

static gboolean handleKeyPress(GdkEventKey* k) {
    if (!k || g.modalDepth > 0 || !g.window) return FALSE;
    for (auto& b : g_binds) {
        if (bindMatches(k, b)) {
            doAction(b.id);
            return TRUE;
        }
    }
    return FALSE;
}

// ---------------------------------------------------------------- window

static void buildWindow() {
    GtkWidget* win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    g.window = win;
    gtk_widget_set_app_paintable(win, TRUE);
    GdkVisual* rgba = gdk_screen_get_rgba_visual(gtk_widget_get_screen(win));
    if (rgba) gtk_widget_set_visual(win, rgba);
    gtk_style_context_add_class(gtk_widget_get_style_context(win), "wt-main-window");
    gtk_window_set_title(GTK_WINDOW(win), "WTerminal");
    gtk_window_set_default_size(GTK_WINDOW(win), 1040, 520);
    gtk_window_set_position(GTK_WINDOW(win), GTK_WIN_POS_CENTER);
    std::string icon = assetPath("terminal.png");
    if (fs::exists(icon)) {
        GError* err = nullptr;
        gtk_window_set_icon_from_file(GTK_WINDOW(win), icon.c_str(), &err);
        if (err) g_error_free(err);
    }
    g_signal_connect(win, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer) { gtk_main_quit(); }), nullptr);

    GtkWidget* hb = gtk_header_bar_new();
    g.headerbar = hb;
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(hb), TRUE);
    // Windows Terminal shows no app icon in the titlebar; keep only caption buttons.
    gtk_header_bar_set_decoration_layout(GTK_HEADER_BAR(hb), ":minimize,maximize,close");
    gtk_header_bar_set_has_subtitle(GTK_HEADER_BAR(hb), FALSE);
    gtk_header_bar_set_title(GTK_HEADER_BAR(hb), nullptr);

    GtkWidget* titleBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(titleBox, TRUE);
    gtk_widget_set_valign(titleBox, GTK_ALIGN_FILL);
    gtk_style_context_add_class(gtk_widget_get_style_context(titleBox), "wt-title");

    g.tabsBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_valign(g.tabsBox, GTK_ALIGN_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(g.tabsBox), "wt-tabs");
    gtk_box_pack_start(GTK_BOX(titleBox), g.tabsBox, FALSE, FALSE, 0);

    g.newTabBtn = gtk_button_new_from_icon_name("list-add-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(g.newTabBtn), GTK_RELIEF_NONE);
    gtk_widget_set_focus_on_click(g.newTabBtn, FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(g.newTabBtn), "wt-iconbtn");
    gtk_widget_set_tooltip_text(g.newTabBtn, "Open a new tab");
    {
        GtkWidget* img = gtk_bin_get_child(GTK_BIN(g.newTabBtn));
        if (GTK_IS_IMAGE(img)) gtk_image_set_pixel_size(GTK_IMAGE(img), 12);
    }
    g_signal_connect(g.newTabBtn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer) {
        createTab(g.current ? g.current->cwd : g.initialCwd, {});
    }), nullptr);

    g.dropdownBtn = gtk_button_new_from_icon_name("pan-down-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(g.dropdownBtn), GTK_RELIEF_NONE);
    gtk_widget_set_focus_on_click(g.dropdownBtn, FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(g.dropdownBtn), "wt-iconbtn");
    gtk_widget_set_tooltip_text(g.dropdownBtn, "Open a new tab (dropdown)");
    {
        GtkWidget* img = gtk_bin_get_child(GTK_BIN(g.dropdownBtn));
        if (GTK_IS_IMAGE(img)) gtk_image_set_pixel_size(GTK_IMAGE(img), 12);
    }
    g_signal_connect(g.dropdownBtn, "clicked", G_CALLBACK(onDropdownClicked), nullptr);

    gtk_widget_set_valign(g.newTabBtn, GTK_ALIGN_END);
    gtk_widget_set_valign(g.dropdownBtn, GTK_ALIGN_END);
    gtk_box_pack_start(GTK_BOX(titleBox), g.newTabBtn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(titleBox), g.dropdownBtn, FALSE, FALSE, 0);
    GtkWidget* spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_box_pack_start(GTK_BOX(titleBox), spacer, TRUE, TRUE, 0);

    gtk_header_bar_set_custom_title(GTK_HEADER_BAR(hb), titleBox);
    gtk_window_set_titlebar(GTK_WINDOW(win), hb);

    GtkWidget* overlay = gtk_overlay_new();
    GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g.stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(g.stack), GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT_RIGHT);
    gtk_stack_set_transition_duration(GTK_STACK(g.stack), 120);
    gtk_box_pack_start(GTK_BOX(vbox), g.stack, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(overlay), vbox);

    GtkWidget* toast = gtk_revealer_new();
    g.toastRevealer = toast;
    gtk_revealer_set_transition_type(GTK_REVEALER(toast), GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
    gtk_widget_set_halign(toast, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(toast, GTK_ALIGN_END);
    gtk_widget_set_margin_bottom(toast, 24);
    GtkWidget* toastBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(toastBox), "toast");
    g.toastLabel = gtk_label_new("");
    gtk_box_pack_start(GTK_BOX(toastBox), g.toastLabel, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(toast), toastBox);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), toast);

    gtk_container_add(GTK_CONTAINER(win), overlay);
    gtk_widget_show_all(win);
    gtk_revealer_set_reveal_child(GTK_REVEALER(toast), FALSE);
}

// ---------------------------------------------------------------- main

static void printUsage() {
    std::cout
        << "wterminal " << kVersion << " - a Linux terminal with a Windows 11-inspired interface\n"
        << "Usage: wterminal [options] [-e command [args...]]\n"
        << "  --working-directory <dir>  Start in dir\n"
        << "  -e, --execute <cmd...>     Run cmd instead of a shell\n"
        << "  --maximized                Start maximized\n"
        << "  --fullscreen               Start fullscreen\n"
        << "  --geometry <COLSxROWS>     Initial size in columns x rows\n"
        << "  --help                     Show this help\n"
        << "  --version                  Show version\n"
        << "\nSet as default terminal (only if you choose to):\n"
        << "  sudo update-alternatives --set x-terminal-emulator /usr/bin/wterminal\n";
}

int main(int argc, char** argv) {
    bool startMax = false, startFull = false;
    std::string cwd;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") { printUsage(); return 0; }
        if (a == "--version") { std::cout << kVersion << "\n"; return 0; }
        if (a == "-e" || a == "--execute") {
            for (int j = i + 1; j < argc; ++j) g.initialCommand.push_back(argv[j]);
            break;
        }
        if (a == "--working-directory" && i + 1 < argc) { cwd = argv[++i]; continue; }
        if (a.rfind("--working-directory=", 0) == 0) { cwd = a.substr(20); continue; }
        if (a == "--maximized") { startMax = true; continue; }
        if (a == "--fullscreen") { startFull = true; continue; }
        if (a == "--geometry" && i + 1 < argc) { ++i; continue; }
        if (a.rfind("--geometry=", 0) == 0) continue;
        if (!a.empty() && a[0] != '-' && fs::is_directory(a)) { cwd = a; continue; }
    }

    gchar* resolved = g_find_program_in_path(argv[0]);
    g.selfPath = resolved ? resolved : fs::absolute(argv[0]).string();
    g_free(resolved);

    gtk_init(&argc, &argv);
    loadSettings();
    loadCss();
    updatePageBgCss();
    buildBinds();
    buildWindow();

    g.initialCwd = fs::is_directory(cwd) ? fs::absolute(cwd).string() : fs::current_path().string();
    if (g.initialCwd.empty()) {
        const char* home = g_getenv("HOME");
        g.initialCwd = home ? home : "/";
    }

    createTab(g.initialCwd, g.initialCommand);
    if (startMax) gtk_window_maximize(GTK_WINDOW(g.window));
    if (startFull) { gtk_window_fullscreen(GTK_WINDOW(g.window)); g.fullscreen = true; }
    gtk_widget_show_all(g.window);
    cascadeWindow(g.window);
    gtk_window_present(GTK_WINDOW(g.window));
    gtk_main();
    return 0;
}
