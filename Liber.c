/*  @8192bits 
 *  25.12.2026
 *  Liber — book-style PDF reader (GTK3 + Poppler + Cairo) 
 */
 
#include <gtk/gtk.h>
#include <poppler.h>
#include <math.h>

#define MARGIN      8.0      /* black border around the book (px)     */
#define EDGE    20.0     /* maximum width of a grey page edge     */
#define TURN_US   400000   /* duration of a page turn (µs)          */
#define CACHE_MAX  8        /* rendered pages kept in memory         */
#define ZOOM_MAX   5.0
#define RENDER_MAX  4000     /* maximum height of a rendered page     */
#define HISTORY_MAX 64      /* link jumps we remember                */

typedef struct {
    int page, w, h;
    cairo_surface_t *surf;
    guint64 last_use;
} CacheEntry;

typedef struct {
    GtkWidget *window, *canvas;
    PopplerDocument *doc;
    int n;                  /* number of pages                       */
    double pw, ph;          /* reference page size (PDF points)      */
    int view;                /* 0 = cover; view v = 2v-1 | 2v         */
    int target;              /* destination view during the animation */
    gboolean animating;
    gint64 start;
    double t;               /* progress 0..1                         */
    guint tick, idle;
    CacheEntry cache[CACHE_MAX];
    guint64 clock;
    gboolean fullscreen;

    gboolean pressed;         /* button held down: click or drag?              */
    double press_x, press_y;
    gboolean resizing;         /* dragging the corner to change the size        */
    double resize_x, resize_y;/* pointer (screen) at the start                 */
    int resize_h;            /* book height at the start                      */
    int book_height;            /* current book height in windowed mode          */
    double zoom;            /* 1 = whole book                                */
    double tx, ty;          /* offset of the zoomed content                  */
    gboolean panning;         /* dragging the zoomed page                      */
    double pan_tx, pan_ty;
    struct { int page; GList *list; } links[2];   /* left and right pages */
    int history[HISTORY_MAX];   /* views from which a link was followed */
    int history_len;
} App;

/* Geometry: spine in the middle, one page (bw x bh) on each side */
typedef struct { double cx, y, bw, bh; } Geo;

static int last_view(App *a)            { return a->n / 2; }
static int left_page(App *a, int v) { return (v > 0 && 2 * v - 1 < a->n) ? 2 * v - 1 : -1; }
static int right_page(App *a, int v) { return (2 * v < a->n) ? 2 * v : -1; }

/* ---------- geometry ---------- */

/* Grey page edge: its thickness follows the number of pages on that side */
static double edge_width(App *a, int pages)
{
    if (pages <= 0)
        return 0;
    return ceil(MAX(3.0, EDGE * pages / a->n));
}

/* The open book fills the whole window, spine in the middle. The window
 * never changes size when a page is turned. */
static Geo geometrie(App *a)
{
    double W = gtk_widget_get_allocated_width(a->canvas);
    double H = gtk_widget_get_allocated_height(a->canvas);
    double margin = a->fullscreen ? MARGIN : 0;
    double s = MIN((W - 2 * (margin + EDGE)) / (2 * a->pw),
                   (H - 2 * margin) / a->ph);
    s = MAX(s, 0.05);
    Geo g = { floor(W / 2), 0, floor(a->pw * s), floor(a->ph * s) };
    g.y = floor((H - g.bh) / 2);
    return g;
}

/* Rectangle actually covered by the book (both views while turning) */
static cairo_rectangle_int_t book_rect(App *a)
{
    Geo g = geometrie(a);
    double left = 0, right = 0;
    int views[] = { a->view, a->animating ? a->target : a->view };
    for (int i = 0; i < 2; i++) {
        int v = views[i];
        if (left_page(a, v) >= 0)
            left = MAX(left, g.bw + edge_width(a, 2 * v - 1));
        if (right_page(a, v) >= 0)
            right = MAX(right, g.bw + edge_width(a, a->n - (2 * v + 1)));
    }
    cairo_rectangle_int_t r = { g.cx - left, g.y, left + right, g.bh };
    return r;
}

/* Clicks in the transparent area go to whatever is behind */
static void update_shape(App *a)
{
    if (!a->doc)
        return;
    cairo_region_t *canvas = NULL;
    if (!a->fullscreen && !gtk_window_get_decorated(GTK_WINDOW(a->window))) {
        cairo_rectangle_int_t r = book_rect(a);
        canvas = cairo_region_create_rectangle(&r);
    }
    gtk_widget_input_shape_combine_region(a->window, canvas);
    if (canvas)
        cairo_region_destroy(canvas);
}

/* ---------- zoom: the content grows, the window does not change ---------- */

/* Area of the window in which the zoomed content is seen */
static cairo_rectangle_int_t viewport(App *a)
{
    if (!a->fullscreen)
        return book_rect(a);
    cairo_rectangle_int_t r = { 0, 0, gtk_widget_get_allocated_width(a->canvas),
                                gtk_widget_get_allocated_height(a->canvas) };
    return r;
}

/* Offset on one axis: stay within the book, center it if it is small */
static double clamp_axis(double t, double v, double vl, double c, double cl, double z)
{
    if (cl * z <= vl)
        return v + (vl - cl * z) / 2 - c * z;
    return CLAMP(t, v + vl - (c + cl) * z, v - c * z);
}

static void clamp_view(App *a)
{
    if (!a->doc || a->zoom <= 1) {
        a->tx = a->ty = 0;
        return;
    }
    cairo_rectangle_int_t v = viewport(a), c = book_rect(a);
    a->tx = clamp_axis(a->tx, v.x, v.width, c.x, c.width, a->zoom);
    a->ty = clamp_axis(a->ty, v.y, v.height, c.y, c.height, a->zoom);
}

/* Change the zoom while keeping the point (px, py) still */
static void set_zoom(App *a, double z, double px, double py)
{
    if (!a->doc || a->animating)
        return;
    z = CLAMP(z, 1.0, ZOOM_MAX);
    if (z < 1.02)
        z = 1;
    a->tx = px - (px - a->tx) / a->zoom * z;
    a->ty = py - (py - a->ty) / a->zoom * z;
    a->zoom = z;
    clamp_view(a);
    gtk_widget_queue_draw(a->canvas);
}

static void zoom_center(App *a, double factor)
{
    cairo_rectangle_int_t v = viewport(a);
    set_zoom(a, a->zoom * factor, v.x + v.width / 2.0, v.y + v.height / 2.0);
}

static void glisser_vue(App *a, double dx, double dy)
{
    a->tx += dx;
    a->ty += dy;
    clamp_view(a);
    gtk_widget_queue_draw(a->canvas);
}

/* Only the height is chosen: the width follows from it, so the book's
 * proportions never change. The window cannot be resized
 * any other way. */
static void set_book_height(App *a, int h)
{
    if (!a->doc || a->fullscreen)
        return;
    GdkDisplay *screen = gtk_widget_get_display(a->window);
    GdkWindow *gw = gtk_widget_get_window(a->window);
    GdkMonitor *m = gw ? gdk_display_get_monitor_at_window(screen, gw)
                       : gdk_display_get_primary_monitor(screen);
    if (!m)
        m = gdk_display_get_monitor(screen, 0);
    GdkRectangle r;
    gdk_monitor_get_workarea(m, &r);

    /* at most: the open book fits on the screen */
    int hmax = (int)MIN(r.height * 0.95,
                        (r.width - 2 * EDGE) * a->ph / (2 * a->pw));
    h = CLAMP(h, MIN(250, hmax), hmax);
    a->book_height = h;
    int w = (int)(2 * ceil(a->pw * h / a->ph) + 2 * EDGE);
    gtk_widget_set_size_request(a->canvas, w, h);
    gtk_window_resize(GTK_WINDOW(a->window), w, h);
}

/* ---------- rendering and cache ---------- */

static cairo_surface_t *page_surface(App *a, int page, Geo g)
{
    int scale = gtk_widget_get_scale_factor(a->canvas);
    double k = MIN(scale * a->zoom, MAX(scale, RENDER_MAX / g.bh));
    int w = (int)(g.bw * k), h = (int)(g.bh * k);
    CacheEntry *victim = &a->cache[0];

    for (int i = 0; i < CACHE_MAX; i++) {
        CacheEntry *e = &a->cache[i];
        if (e->surf && e->page == page && e->w == w && e->h == h) {
            e->last_use = ++a->clock;
            return e->surf;
        }
        if (!e->surf || (victim->surf && e->last_use < victim->last_use))
            victim = e;
    }

    if (victim->surf)
        cairo_surface_destroy(victim->surf);

    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
    cairo_t *cr = cairo_create(s);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);

    PopplerPage *p = poppler_document_get_page(a->doc, page);
    if (p) {
        double lw, lh;
        poppler_page_get_size(p, &lw, &lh);
        k = MIN(w / lw, h / lh);
        cairo_translate(cr, (w - lw * k) / 2, (h - lh * k) / 2);
        cairo_scale(cr, k, k);
        poppler_page_render(p, cr);
        g_object_unref(p);
    }
    cairo_destroy(cr);
    cairo_surface_set_device_scale(s, w / g.bw, h / g.bh);

    *victim = (CacheEntry){ page, w, h, s, ++a->clock };
    return s;
}

static void clear_cache(App *a)
{
    for (int i = 0; i < CACHE_MAX; i++)
        if (a->cache[i].surf) {
            cairo_surface_destroy(a->cache[i].surf);
            a->cache[i].surf = NULL;
        }
}

/* Prepare the neighbouring pages ahead of time, when idle */
static gboolean prefetch(gpointer data)
{
    App *a = data;
    if (a->doc && !a->animating && a->zoom <= 1) {
        Geo g = geometrie(a);
        int neighbours[] = { left_page(a, a->view + 1), right_page(a, a->view + 1),
                           a->view > 0 ? left_page(a, a->view - 1) : -1,
                           a->view > 0 ? right_page(a, a->view - 1) : -1 };
        for (int i = 0; i < 4; i++)
            if (neighbours[i] >= 0)
                page_surface(a, neighbours[i], g);
    }
    a->idle = 0;
    return G_SOURCE_REMOVE;
}

/* ---------- drawing ---------- */

/* Draw a page on one side of the spine; "f" (0..1) squeezes it
 * horizontally towards the spine to simulate the rotation. */
static void draw_page(App *a, cairo_t *cr, Geo g, int page, gboolean right, double f)
{
    if (page < 0 || f <= 0.001)
        return;

    cairo_surface_t *s = page_surface(a, page, g);
    cairo_save(cr);
    cairo_translate(cr, g.cx, g.y);
    cairo_scale(cr, f, 1);
    double x = right ? 0 : -g.bw;
    cairo_set_source_surface(cr, s, x, 0);
    cairo_rectangle(cr, x, 0, g.bw, g.bh);
    cairo_fill(cr);

    if (f < 1) {            /* shadow on the turning page */
        double side = right ? g.bw : -g.bw;
        cairo_pattern_t *p = cairo_pattern_create_linear(0, 0, side, 0);
        cairo_pattern_add_color_stop_rgba(p, 0, 0, 0, 0, 0.30 * (1 - f));
        cairo_pattern_add_color_stop_rgba(p, 1, 0, 0, 0, 0.08 * (1 - f));
        cairo_set_source(cr, p);
        cairo_rectangle(cr, x, 0, g.bw, g.bh);
        cairo_fill(cr);
        cairo_pattern_destroy(p);
    }
    cairo_restore(cr);
}

static void draw_edge(cairo_t *cr, double x, double y, double w, double h)
{
    if (w <= 0)
        return;
    cairo_set_source_rgb(cr, 0.82, 0.82, 0.80);
    cairo_rectangle(cr, x, y, w, h);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.66, 0.66, 0.64);
    for (double i = 2; i < w; i += 3) {
        cairo_rectangle(cr, x + i, y, 1, h);
        cairo_fill(cr);
    }
}

static gboolean on_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
    (void)w;
    App *a = data;
    /* black background in full screen only */
    gboolean transparent = !a->fullscreen &&
        gdk_screen_is_composited(gtk_widget_get_screen(a->canvas));
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, transparent ? 0 : 1);
    cairo_paint(cr);
    cairo_restore(cr);
    if (!a->doc)
        return FALSE;

    Geo g = geometrie(a);
    int v = a->view, c = a->animating ? a->target : a->view;
    int still_left = left_page(a, v), still_right = right_page(a, v);

    if (a->animating) {
        /* under the turning page, the next page is already visible */
        if (c > v) still_right = right_page(a, c);
        else       still_left = left_page(a, c);
    }

    cairo_save(cr);
    if (a->zoom > 1) {
        clamp_view(a);
        cairo_rectangle_int_t r = viewport(a);
        cairo_rectangle(cr, r.x, r.y, r.width, r.height);
        cairo_clip(cr);
        cairo_translate(cr, a->tx, a->ty);
        cairo_scale(cr, a->zoom, a->zoom);
    }

    /* page edges, outside the pages */
    int read_pages = MAX(0, 2 * v - 1), remaining = MAX(0, a->n - (2 * v + 1));
    if (right_page(a, v) >= 0 || a->animating)
        draw_edge(cr, g.cx + g.bw, g.y, edge_width(a, remaining), g.bh);
    if (v > 0) {
        double t = edge_width(a, read_pages);
        draw_edge(cr, g.cx - g.bw - t, g.y, t, g.bh);
    }

    draw_page(a, cr, g, still_left, FALSE, 1);
    draw_page(a, cr, g, still_right, TRUE, 1);

    if (a->animating) {
        double angle = a->t * G_PI;
        double f = fabs(cos(angle));
        gboolean forward = c > v;
        if (a->t < 0.5)     /* the front folds towards the spine */
            draw_page(a, cr, g, forward ? right_page(a, v) : left_page(a, v), forward, f);
        else                /* the back unfolds on the other side */
            draw_page(a, cr, g, forward ? left_page(a, c) : right_page(a, c), !forward, f);
    }
    cairo_restore(cr);
    return FALSE;
}

/* ---------- navigation ---------- */

static void update_title(App *a)
{
    int g = left_page(a, a->view), d = right_page(a, a->view);
    char *t;
    if (g >= 0 && d >= 0)
        t = g_strdup_printf("Liber — pages %d-%d / %d", g + 1, d + 1, a->n);
    else
        t = g_strdup_printf("Liber — page %d / %d", (g >= 0 ? g : d) + 1, a->n);
    gtk_window_set_title(GTK_WINDOW(a->window), t);
    g_free(t);
}

static void finish_turn(App *a)
{
    if (!a->animating)
        return;
    a->animating = FALSE;
    a->view = a->target;
    if (a->tick) {
        gtk_widget_remove_tick_callback(a->canvas, a->tick);
        a->tick = 0;
    }
    update_title(a);
    update_shape(a);
    gtk_widget_queue_draw(a->canvas);
    if (!a->idle)
        a->idle = g_idle_add_full(G_PRIORITY_LOW, prefetch, a, NULL);
}

static gboolean on_tick(GtkWidget *w, GdkFrameClock *clock, gpointer data)
{
    App *a = data;
    gint64 now = gdk_frame_clock_get_frame_time(clock);
    if (a->start == 0)
        a->start = now;
    double x = (double)(now - a->start) / TURN_US;
    if (x >= 1) {
        a->tick = 0;
        finish_turn(a);
        return G_SOURCE_REMOVE;
    }
    a->t = x * x * (3 - 2 * x);     /* ease in and out */
    gtk_widget_queue_draw(w);
    return G_SOURCE_CONTINUE;
}

static void go_to(App *a, int view)
{
    if (!a->doc)
        return;
    finish_turn(a);            /* fast clicks: finish the current page turn */
    view = CLAMP(view, 0, last_view(a));
    if (view == a->view)
        return;

    /* render the pages before animating to avoid a stutter */
    Geo g = geometrie(a);
    int pages[] = { left_page(a, view), right_page(a, view) };
    for (int i = 0; i < 2; i++)
        if (pages[i] >= 0)
            page_surface(a, pages[i], g);

    if (a->zoom > 1) {      /* zoomed: switch directly, at the top left */
        a->view = view;
        a->tx = a->ty = 1e9;
        clamp_view(a);
        update_title(a);
        update_shape(a);
        gtk_widget_queue_draw(a->canvas);
        return;
    }

    a->target = view;
    a->animating = TRUE;
    a->start = 0;
    a->t = 0;
    update_shape(a);
    a->tick = gtk_widget_add_tick_callback(a->canvas, on_tick, a, NULL);
}

static int current_view(App *a) { return a->animating ? a->target : a->view; }

/* ---------- links ---------- */

static void clear_links(App *a)
{
    for (int i = 0; i < 2; i++) {
        if (a->links[i].list)
            poppler_page_free_link_mapping(a->links[i].list);
        a->links[i].list = NULL;
        a->links[i].page = -1;
    }
}

/* The action of the link under window point (px, py), or NULL */
static PopplerAction *link_at(App *a, double px, double py)
{
    if (!a->doc || a->animating)
        return NULL;
    Geo g = geometrie(a);
    if (a->zoom > 1) {
        px = (px - a->tx) / a->zoom;
        py = (py - a->ty) / a->zoom;
    }
    gboolean right = px >= g.cx;
    int page = right ? right_page(a, a->view) : left_page(a, a->view);
    double x = px - (right ? g.cx : g.cx - g.bw), y = py - g.y;
    if (page < 0 || x < 0 || x >= g.bw || y < 0 || y >= g.bh)
        return NULL;

    PopplerPage *p = poppler_document_get_page(a->doc, page);
    if (!p)
        return NULL;
    double lw, lh;
    poppler_page_get_size(p, &lw, &lh);
    if (a->links[right].page != page) {
        if (a->links[right].list)
            poppler_page_free_link_mapping(a->links[right].list);
        a->links[right].list = poppler_page_get_link_mapping(p);
        a->links[right].page = page;
    }
    g_object_unref(p);

    /* pixels -> PDF points (origin at the bottom left) */
    double k = MIN(g.bw / lw, g.bh / lh);
    double X = (x - (g.bw - lw * k) / 2) / k;
    double Y = lh - (y - (g.bh - lh * k) / 2) / k;

    for (GList *l = a->links[right].list; l; l = l->next) {
        PopplerLinkMapping *m = l->data;
        if (X >= m->area.x1 && X <= m->area.x2 && Y >= m->area.y1 && Y <= m->area.y2)
            return m->action;
    }
    return NULL;
}

static void go_to_page(App *a, int page)
{
    page = CLAMP(page, 0, a->n - 1);
    int view = (page + 1) / 2;
    if (view != a->view) {
        if (a->history_len == HISTORY_MAX)
            memmove(a->history, a->history + 1, --a->history_len * sizeof(int));
        a->history[a->history_len++] = a->view;
        go_to(a, view);
    }
    if (a->zoom > 1 && page == right_page(a, view) && page > 0) {
        Geo g = geometrie(a);       /* zoomed: show the right page */
        a->tx = viewport(a).x - g.cx * a->zoom;
        clamp_view(a);
        gtk_widget_queue_draw(a->canvas);
    }
}

static void go_back(App *a)
{
    if (a->history_len > 0)
        go_to(a, a->history[--a->history_len]);
}

static void follow(App *a, PopplerAction *action)
{
    if (action->type == POPPLER_ACTION_GOTO_DEST) {
        PopplerDest *d = action->goto_dest.dest;
        PopplerDest *found = NULL;
        if (d && d->type == POPPLER_DEST_NAMED)
            d = found = poppler_document_find_dest(a->doc, d->named_dest);
        if (d && d->page_num > 0)
            go_to_page(a, d->page_num - 1);
        if (found)
            poppler_dest_free(found);
    } else if (action->type == POPPLER_ACTION_NAMED) {
        const char *name = action->named.named_dest;
        if (!g_strcmp0(name, "NextPage"))       go_to(a, a->view + 1);
        else if (!g_strcmp0(name, "PrevPage"))  go_to(a, a->view - 1);
        else if (!g_strcmp0(name, "FirstPage")) go_to_page(a, 0);
        else if (!g_strcmp0(name, "LastPage"))  go_to_page(a, a->n - 1);
    } else if (action->type == POPPLER_ACTION_URI) {
        /* a PDF must not be able to launch just anything: web and mail only */
        const char *u = action->uri.uri;
        if (u && (!g_ascii_strncasecmp(u, "http://", 7) ||
                  !g_ascii_strncasecmp(u, "https://", 8) ||
                  !g_ascii_strncasecmp(u, "mailto:", 7)))
            gtk_show_uri_on_window(GTK_WINDOW(a->window), u, GDK_CURRENT_TIME, NULL);
    }
}

static void set_cursor(App *a, gboolean hand)
{
    GdkWindow *w = gtk_widget_get_window(a->canvas);
    if (!w)
        return;
    GdkCursor *c = hand ? gdk_cursor_new_from_name(gdk_window_get_display(w), "pointer")
                         : NULL;
    gdk_window_set_cursor(w, c);
    g_clear_object(&c);
}

/* ---------- opening ---------- */

static gboolean open_document(App *a, GFile *file)
{
    GError *err = NULL;
    char *uri = g_file_get_uri(file);
    PopplerDocument *doc = poppler_document_new_from_file(uri, NULL, &err);
    g_free(uri);

    if (!doc || poppler_document_get_n_pages(doc) < 1) {
        g_printerr("Cannot open the PDF: %s\n", err ? err->message : "empty document");
        g_clear_error(&err);
        g_clear_object(&doc);
        return FALSE;
    }

    finish_turn(a);
    clear_cache(a);
    clear_links(a);
    a->history_len = 0;
    g_clear_object(&a->doc);
    a->doc = doc;
    a->n = poppler_document_get_n_pages(doc);
    a->view = 0;
    a->zoom = 1;

    PopplerPage *p = poppler_document_get_page(doc, 0);
    poppler_page_get_size(p, &a->pw, &a->ph);
    g_object_unref(p);

    update_title(a);
    set_book_height(a, G_MAXINT / 2);    /* the largest that fits */
    update_shape(a);
    gtk_widget_queue_draw(a->canvas);
    return TRUE;
}

static void open_dialog(App *a)
{
    GtkFileChooserNative *d = gtk_file_chooser_native_new(
        "Open a PDF", GTK_WINDOW(a->window),
        GTK_FILE_CHOOSER_ACTION_OPEN, "Open", "Cancel");
    GtkFileFilter *f = gtk_file_filter_new();
    gtk_file_filter_set_name(f, "PDF");
    gtk_file_filter_add_mime_type(f, "application/pdf");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(d), f);

    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        GFile *g = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(d));
        open_document(a, g);
        g_object_unref(g);
    }
    g_object_unref(d);
}

/* ---------- events ---------- */

static void click(App *a, double ex)
{
    Geo g = geometrie(a);

    /* click on a page edge: proportional jump within that stack of pages */
    double d = ex - (g.cx + g.bw);
    double tr = edge_width(a, a->n - (2 * a->view + 1));
    double tl = edge_width(a, 2 * a->view - 1);
    if (d >= 0 && d < tr) {
        int rest = last_view(a) - a->view;
        go_to(a, a->view + 1 + (int)(d / tr * rest));
    } else if (ex < g.cx - g.bw && ex >= g.cx - g.bw - tl) {
        double k = (ex - (g.cx - g.bw - tl)) / tl;
        go_to(a, (int)(k * a->view));
    } else {
        go_to(a, current_view(a) + (ex >= g.cx ? 1 : -1));
    }
}

static gboolean on_press(GtkWidget *w, GdkEventButton *e, gpointer data)
{
    (void)w;
    App *a = data;
    if (a->doc && e->type == GDK_BUTTON_PRESS && e->button == 1) {
        a->pressed = TRUE;
        a->press_x = e->x;
        a->press_y = e->y;
    }
    return TRUE;
}

static gboolean on_motion(GtkWidget *w, GdkEventMotion *e, gpointer data)
{
    App *a = data;
    if (!(e->state & GDK_BUTTON1_MASK)) {
        set_cursor(a, link_at(a, e->x, e->y) != NULL);
        return TRUE;
    }
    if (a->resizing) {
        /* follow whichever of the two movements enlarges the most */
        double dy = e->y_root - a->resize_y;
        double dx = (e->x_root - a->resize_x) * a->ph / (2 * a->pw);
        set_book_height(a, a->resize_h + (int)(fabs(dx) > fabs(dy) ? dx : dy));
        return TRUE;
    }
    if (a->panning) {
        a->tx = a->pan_tx;
        a->ty = a->pan_ty;
        glisser_vue(a, e->x - a->press_x, e->y - a->press_y);
        return TRUE;
    }
    if (!a->pressed || (a->fullscreen && a->zoom <= 1) ||
        !gtk_drag_check_threshold(w, a->press_x, a->press_y, e->x, e->y))
        return TRUE;
    a->pressed = FALSE;       /* it was not a click */
    if (a->zoom > 1) {
        a->panning = TRUE;
        a->pan_tx = a->tx;
        a->pan_ty = a->ty;
        return TRUE;
    }

    cairo_rectangle_int_t r = book_rect(a);
    GtkWindow *f = GTK_WINDOW(a->window);
    if (a->press_x > r.x + r.width - 40 && a->press_y > r.y + r.height - 40)
    {
        a->resizing = TRUE;
        a->resize_x = e->x_root;
        a->resize_y = e->y_root;
        a->resize_h = a->book_height;
    }
    else
        gtk_window_begin_move_drag(f, 1, e->x_root, e->y_root, e->time);
    return TRUE;
}

static gboolean on_release(GtkWidget *w, GdkEventButton *e, gpointer data)
{
    (void)w;
    App *a = data;
    if (e->button == 1)
        a->resizing = a->panning = FALSE;
    if (a->pressed && e->button == 1) {
        a->pressed = FALSE;
        PopplerAction *link = link_at(a, a->press_x, a->press_y);
        if (link) {
            set_cursor(a, FALSE);
            follow(a, link);
        } else if (a->zoom <= 1) {
            click(a, a->press_x);
        }
    }
    return TRUE;
}

static gboolean on_scroll(GtkWidget *w, GdkEventScroll *e, gpointer data)
{
    (void)w;
    App *a = data;
    int sens = e->direction == GDK_SCROLL_UP ? 1 :
               e->direction == GDK_SCROLL_DOWN ? -1 : 0;

    if (e->state & GDK_CONTROL_MASK) {          /* zoom under the pointer */
        if (sens)
            set_zoom(a, a->zoom * (sens > 0 ? 1.2 : 1 / 1.2), e->x, e->y);
    } else if (e->state & GDK_SHIFT_MASK) {     /* window size */
        if (sens)
            set_book_height(a, sens > 0 ? a->book_height * 1.08 : a->book_height / 1.08);
    } else if (a->zoom > 1) {                   /* move around the page */
        double dx = e->direction == GDK_SCROLL_LEFT ? 80 :
                    e->direction == GDK_SCROLL_RIGHT ? -80 : 0;
        glisser_vue(a, dx, sens * 80);
    } else if (!a->animating && sens) {
        go_to(a, a->view - sens);
    }
    return TRUE;
}

static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer data)
{
    App *a = data;
    if (e->keyval == GDK_KEY_b ||
        (e->keyval == GDK_KEY_Left && (e->state & GDK_MOD1_MASK))) {
        go_back(a);
        return TRUE;
    }
    switch (e->keyval) {
    case GDK_KEY_Right: case GDK_KEY_Page_Down: case GDK_KEY_space:
        go_to(a, current_view(a) + 1); break;
    case GDK_KEY_Left: case GDK_KEY_Page_Up: case GDK_KEY_BackSpace:
        go_to(a, current_view(a) - 1); break;
    case GDK_KEY_Home: go_to(a, 0); break;
    case GDK_KEY_End:  if (a->doc) go_to(a, last_view(a)); break;
    case GDK_KEY_o:    open_dialog(a); break;
    case GDK_KEY_plus: case GDK_KEY_KP_Add:
        zoom_center(a, 1.25); break;
    case GDK_KEY_minus: case GDK_KEY_KP_Subtract:
        zoom_center(a, 1 / 1.25); break;
    case GDK_KEY_0: case GDK_KEY_KP_0:
        zoom_center(a, 0); break;
    case GDK_KEY_f: case GDK_KEY_F11:
        if (a->fullscreen) gtk_window_unfullscreen(GTK_WINDOW(w));
        else {
            /* full screen requires a resizable window */
            gtk_window_set_resizable(GTK_WINDOW(w), TRUE);
            gtk_window_fullscreen(GTK_WINDOW(w));
        }
        break;
    case GDK_KEY_d:         /* show / hide the title bar */
        gtk_window_set_decorated(GTK_WINDOW(w), !gtk_window_get_decorated(GTK_WINDOW(w)));
        update_shape(a);
        break;
    case GDK_KEY_Escape:
        if (a->zoom > 1)
            zoom_center(a, 0);
        else if (a->fullscreen)
            gtk_window_unfullscreen(GTK_WINDOW(w));
        break;
    case GDK_KEY_q: gtk_widget_destroy(w); break;
    default: return FALSE;
    }
    return TRUE;
}

static void on_size(GtkWidget *w, GdkRectangle *r, gpointer data)
{
    (void)w;
    App *a = data;
    static int lw, lh;
    if (r->width != lw || r->height != lh) {
        lw = r->width;
        lh = r->height;
        a->zoom = 1;
    }
    update_shape(a);
    if (a->doc && !a->idle)
        a->idle = g_idle_add_full(G_PRIORITY_LOW, prefetch, a, NULL);
}

static gboolean on_state(GtkWidget *w, GdkEventWindowState *e, gpointer data)
{
    (void)w;
    App *a = data;
    gboolean before = a->fullscreen;
    a->fullscreen = (e->new_window_state & GDK_WINDOW_STATE_FULLSCREEN) != 0;
    if (before && !a->fullscreen) {
        gtk_window_set_resizable(GTK_WINDOW(a->window), FALSE);
        set_book_height(a, a->book_height);
    }
    update_shape(a);
    gtk_widget_queue_draw(a->canvas);
    return FALSE;
}

/* Read an .ico. GTK rejects PNG-compressed entries, common in recent
 * icons: in that case we extract the largest one ourselves. */
static GdkPixbuf *read_icon(const char *path)
{
    guchar *d = NULL;
    gsize n = 0;
    if (!g_file_get_contents(path, (char **)&d, &n, NULL))
        return NULL;

    static const guchar png[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    gsize best = 0, size = 0;
    int width = 0;
    int entries = n >= 6 && d[2] == 1 ? d[4] | d[5] << 8 : 0;
    for (int i = 0; i < entries && 6 + 16 * (gsize)(i + 1) <= n; i++) {
        const guchar *e = d + 6 + 16 * i;
        int w = e[0] ? e[0] : 256;
        gsize len = e[8] | e[9] << 8 | e[10] << 16 | (gsize)e[11] << 24;
        gsize pos = e[12] | e[13] << 8 | e[14] << 16 | (gsize)e[15] << 24;
        if (w > width && len >= 8 && pos <= n && len <= n - pos &&
            !memcmp(d + pos, png, 8)) {
            width = w;
            best = pos;
            size = len;
        }
    }

    GdkPixbuf *image = NULL;
    if (size) {
        GdkPixbufLoader *l = gdk_pixbuf_loader_new();
        gboolean ok = gdk_pixbuf_loader_write(l, d + best, size, NULL);
        if (gdk_pixbuf_loader_close(l, NULL) && ok) {
            image = gdk_pixbuf_loader_get_pixbuf(l);
            if (image)
                g_object_ref(image);
        }
        g_object_unref(l);
    }
    g_free(d);
    return image ? image : gdk_pixbuf_new_from_file(path, NULL);
}

/* The icon is looked up relative to the program, not the current folder:
 * ../assets/Liber.ico, then assets/Liber.ico, then the installed icon. */
static GdkPixbuf *find_icon(void)
{
    char *exe = g_file_read_link("/proc/self/exe", NULL);
    char *folder = exe ? g_path_get_dirname(exe) : g_strdup(".");
    char *paths[] = {
        g_build_filename(folder, "..", "assets", "Liber.ico", NULL),
        g_build_filename(folder, "assets", "Liber.ico", NULL),
        g_build_filename(g_get_user_data_dir(), "icons", "Liber.png", NULL),
    };
    GdkPixbuf *image = NULL;
    for (int i = 0; i < 3; i++) {
        if (!image && g_file_test(paths[i], G_FILE_TEST_EXISTS))
            image = read_icon(paths[i]);
        g_free(paths[i]);
    }
    g_free(folder);
    g_free(exe);
    return image;
}

int main(int argc, char **argv)
{
    /* name seen by the desktop: must match Liber.desktop */
    g_set_prgname("Liber");
    g_set_application_name("Liber");

    /* used by "make install": converts the icon to PNG for the menu */
    if (argc == 4 && !strcmp(argv[1], "--convert-icon")) {
        GdkPixbuf *p = read_icon(argv[2]);
        gboolean ok = p && gdk_pixbuf_save(p, argv[3], "png", NULL, NULL);
        g_clear_object(&p);
        if (!ok)
            g_printerr("Cannot convert the icon: %s\n", argv[2]);
        return ok ? 0 : 1;
    }
    gtk_init(&argc, &argv);
    App a = { 0 };
    a.links[0].page = a.links[1].page = -1;
    a.zoom = 1;

    a.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(a.window), "Liber");
    GdkPixbuf *icon = find_icon();
    if (icon) {
        gtk_window_set_icon(GTK_WINDOW(a.window), icon);
        g_object_unref(icon);
    } else {
        g_printerr("Liber.ico icon not found or unreadable\n");
    }
    gtk_window_set_resizable(GTK_WINDOW(a.window), FALSE);

    /* alpha channel, so that areas without a page show the desktop */
    GdkVisual *rgba = gdk_screen_get_rgba_visual(gtk_widget_get_screen(a.window));
    if (rgba)
        gtk_widget_set_visual(a.window, rgba);
    gtk_widget_set_app_paintable(a.window, TRUE);

    a.canvas = gtk_drawing_area_new();
    gtk_window_set_decorated(GTK_WINDOW(a.window), FALSE);
    gtk_window_set_position(GTK_WINDOW(a.window), GTK_WIN_POS_CENTER);
    gtk_widget_add_events(a.canvas, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                  GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK);
    gtk_container_add(GTK_CONTAINER(a.window), a.canvas);

    g_signal_connect(a.canvas, "draw", G_CALLBACK(on_draw), &a);
    g_signal_connect(a.canvas, "button-press-event", G_CALLBACK(on_press), &a);
    g_signal_connect(a.canvas, "motion-notify-event", G_CALLBACK(on_motion), &a);
    g_signal_connect(a.canvas, "button-release-event", G_CALLBACK(on_release), &a);
    g_signal_connect(a.canvas, "scroll-event", G_CALLBACK(on_scroll), &a);
    g_signal_connect(a.canvas, "size-allocate", G_CALLBACK(on_size), &a);
    g_signal_connect(a.window, "key-press-event", G_CALLBACK(on_key), &a);
    g_signal_connect(a.window, "window-state-event", G_CALLBACK(on_state), &a);
    g_signal_connect(a.window, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    if (argc > 1) {
        GFile *f = g_file_new_for_commandline_arg(argv[1]);
        open_document(&a, f);
        g_object_unref(f);
        gtk_widget_show_all(a.window);
    } else {
        gtk_widget_show_all(a.window);
        open_dialog(&a);
    }

    gtk_main();

    if (a.idle)
        g_source_remove(a.idle);
    clear_cache(&a);
    clear_links(&a);
    g_clear_object(&a.doc);
    return 0;
}
