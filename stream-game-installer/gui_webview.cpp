// The page, in a window, without a browser: WebKitGTK hosts the very same HTML the
// launcher serves, pointed at the loopback server the installer already runs. Same
// markup, same CSS, same JavaScript - nothing to keep in step.
#ifdef HAVE_WEBVIEW

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <string>

int run_webview_window(const std::string& title, const std::string& url) {
    gtk_init();

    GtkWidget* window = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(window), title.c_str());
    gtk_window_set_default_size(GTK_WINDOW(window), 1180, 760);

    WebKitWebView* view = WEBKIT_WEB_VIEW(webkit_web_view_new());
    gtk_window_set_child(GTK_WINDOW(window), GTK_WIDGET(view));
    webkit_web_view_load_uri(view, url.c_str());
    gtk_window_present(GTK_WINDOW(window));

    GMainLoop* loop = g_main_loop_new(nullptr, FALSE);
    g_signal_connect_swapped(window, "destroy", G_CALLBACK(g_main_loop_quit), loop);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    return 0;
}

#else

#include <string>

int run_webview_window(const std::string&, const std::string&) { return -1; }

#endif  // HAVE_WEBVIEW
