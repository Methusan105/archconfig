// The GTK window: the launcher's look without a browser. Same palette and the same
// shape as the Windows client - release list, folder, install, transfers, pack - but
// drawn with GTK4, whose CSS takes the page's colours almost verbatim.
#ifdef HAVE_GTK4

#include <gtk/gtk.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using json = nlohmann::json;

constexpr const char* kCss = R"CSS(
window, .background { background: #0f1115; color: #e7ecf3; }
headerbar { background: #171a21; border-bottom: 1px solid #262b36; box-shadow: none; }
.card { background: #171a21; border: 1px solid #262b36; border-radius: 12px; padding: 8px; }
row.card:hover { border-color: #4cc2ff; }
.title { font-weight: 600; font-size: 15px; color: #e7ecf3; }
.meta { font-size: 12.5px; color: #93a0b4; }
.tag { color: #4cc2ff; font-size: 12px; }
entry, button, spinbutton { background: #1e222b; color: #e7ecf3; border: 1px solid #262b36;
                            border-radius: 8px; padding: 6px 8px; }
button:hover { border-color: #4cc2ff; }
button.primary { background: #4cc2ff; border-color: #4cc2ff; color: #04121c; font-weight: 600; }
button.danger { color: #ff6b6b; border-color: #ff6b6b; }
textview, textview text { background: #171a21; color: #93a0b4; font-size: 12px;
                          font-family: monospace; }
label.section { color: #93a0b4; font-size: 11px; font-weight: 600; }
)CSS";

struct App {
    GtkWidget* window = nullptr;
    GtkWidget* list = nullptr;
    GtkWidget* folder = nullptr;
    GtkWidget* view = nullptr;
    GtkTextBuffer* buffer = nullptr;
    GtkWidget* pack_folder = nullptr;
    GtkWidget* pack_out = nullptr;
    GtkWidget* pack_size = nullptr;
    std::vector<std::string> manifests;
    std::string repo;
};

void append(App& app, const std::string& line) {
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(app.buffer, &end);
    gtk_text_buffer_insert(app.buffer, &end, (line + "\n").c_str(), -1);
    GtkTextMark* mark = gtk_text_buffer_create_mark(app.buffer, nullptr, &end, FALSE);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(app.view), mark);
}

// Runs a child and streams its output into the log, so the installer's own bar and
// figures are what the window shows.
void run_child(App& app, std::vector<std::string> arguments) {
    GtkWidget* window = app.window;
    std::thread([&app, arguments, window] {
        std::string command;
        char self[4096] = {};
        const ssize_t length = readlink("/proc/self/exe", self, sizeof self - 1);
        command = length > 0 ? std::string(self, static_cast<size_t>(length)) : "stream_install";
        for (const auto& argument : arguments) {
            command += " '" + argument + "'";
        }
        command += " 2>&1";
        FILE* pipe = popen(command.c_str(), "r");
        if (pipe == nullptr) {
            g_idle_add(
                [](gpointer data) {
                    auto* payload = static_cast<std::pair<App*, std::string>*>(data);
                    append(*payload->first, "  cannot start the installer");
                    delete payload;
                    return G_SOURCE_REMOVE;
                },
                new std::pair<App*, std::string>(&app, ""));
            return;
        }
        char line[4096];
        while (std::fgets(line, sizeof line, pipe) != nullptr) {
            std::string text = line;
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
            auto* payload = new std::pair<App*, std::string>(&app, text);
            g_idle_add(
                [](gpointer data) {
                    auto* item = static_cast<std::pair<App*, std::string>*>(data);
                    append(*item->first, item->second);
                    delete item;
                    return G_SOURCE_REMOVE;
                },
                payload);
        }
        pclose(pipe);
        (void)window;
    }).detach();
}

std::string entry_text(GtkWidget* entry) {
    return gtk_editable_get_text(GTK_EDITABLE(entry));
}

void on_row_activated(GtkListBox* box, GtkListBoxRow* row, gpointer user) {
    auto* app = static_cast<App*>(user);
    const int index = gtk_list_box_row_get_index(row);
    if (index < 0 || index >= static_cast<int>(app->manifests.size())) return;
    const std::string folder = entry_text(app->folder);
    if (folder.empty()) {
        append(*app, "  pick an install folder first");
        return;
    }
    append(*app, "  installing into " + folder);
    run_child(*app, {app->manifests[static_cast<size_t>(index)], folder});
}

void on_install(GtkButton*, gpointer user) {
    auto* app = static_cast<App*>(user);
    GtkListBoxRow* row = gtk_list_box_get_selected_row(GTK_LIST_BOX(app->list));
    if (row == nullptr) {
        append(*app, "  pick a release first");
        return;
    }
    on_row_activated(GTK_LIST_BOX(app->list), row, user);
}

void on_browse(GtkButton*, gpointer user) {
    auto* app = static_cast<App*>(user);
    GtkFileChooserNative* chooser = gtk_file_chooser_native_new(
        "Choose a folder", GTK_WINDOW(app->window), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "Select", "Cancel");
    gtk_native_dialog_set_modal(GTK_NATIVE_DIALOG(chooser), TRUE);
    g_signal_connect(chooser, "response", G_CALLBACK(+[](GtkNativeDialog* dialog, int response,
                                                         gpointer data) {
                       if (response == GTK_RESPONSE_ACCEPT) {
                           GFile* file = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(dialog));
                           if (file != nullptr) {
                               char* path = g_file_get_path(file);
                               if (path != nullptr) {
                                   gtk_editable_set_text(GTK_EDITABLE(data), path);
                                   g_free(path);
                               }
                               g_object_unref(file);
                           }
                       }
                       gtk_native_dialog_destroy(dialog);
                   }),
                   app->folder);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(chooser));
}

void on_pack_folder(GtkButton*, gpointer user) {
    auto* app = static_cast<App*>(user);
    GtkFileChooserNative* chooser = gtk_file_chooser_native_new(
        "Folder to pack", GTK_WINDOW(app->window), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "Select", "Cancel");
    gtk_native_dialog_set_modal(GTK_NATIVE_DIALOG(chooser), TRUE);
    g_signal_connect(chooser, "response", G_CALLBACK(+[](GtkNativeDialog* dialog, int response,
                                                         gpointer data) {
                       if (response == GTK_RESPONSE_ACCEPT) {
                           GFile* file = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(dialog));
                           if (file != nullptr) {
                               char* path = g_file_get_path(file);
                               if (path != nullptr) {
                                   gtk_editable_set_text(GTK_EDITABLE(data), path);
                                   g_free(path);
                               }
                               g_object_unref(file);
                           }
                       }
                       gtk_native_dialog_destroy(dialog);
                   }),
                   app->pack_folder);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(chooser));
}

std::string fetch(const std::string& url) {
    std::string command = "curl -fsSL --max-time 30 '" + url + "'";
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) return "";
    std::string body;
    char buffer[8192];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof buffer, pipe)) > 0) body.append(buffer, got);
    pclose(pipe);
    return body;
}

void load_releases(App& app) {
    while (GtkWidget* child = gtk_widget_get_first_child(app.list)) {
        gtk_list_box_remove(GTK_LIST_BOX(app.list), child);
    }
    app.manifests.clear();
    append(app, "  reading releases…");

    const json releases = json::parse(
        fetch("https://api.github.com/repos/" + app.repo + "/releases?per_page=100").empty()
            ? "[]"
            : fetch("https://api.github.com/repos/" + app.repo + "/releases?per_page=100"),
        nullptr, false);
    if (!releases.is_array()) {
        append(app, "  could not read the release list");
        return;
    }
    for (const auto& release : releases) {
        bool installable = false;
        uint64_t size = 0;
        int parts = 0;
        for (const auto& asset : release["assets"]) {
            const std::string name = asset.value("name", std::string());
            size += asset.value("size", uint64_t {0});
            if (name == "game_installer.json") installable = true;
            if (name.rfind("game_data.tar.", 0) == 0) ++parts;
        }
        if (!installable) continue;

        GtkWidget* row = gtk_list_box_row_new();
        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_widget_add_css_class(box, "card");
        GtkWidget* text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        GtkWidget* title = gtk_label_new(release.value("name", std::string()).c_str());
        gtk_widget_add_css_class(title, "title");
        gtk_label_set_xalign(GTK_LABEL(title), 0);
        char meta[128];
        std::snprintf(meta, sizeof meta, "%d parts  ·  %.2f GiB", parts,
                      static_cast<double>(size) / (1024.0 * 1024.0 * 1024.0));
        GtkWidget* detail = gtk_label_new(meta);
        gtk_widget_add_css_class(detail, "meta");
        gtk_label_set_xalign(GTK_LABEL(detail), 0);
        gtk_box_append(GTK_BOX(text), title);
        gtk_box_append(GTK_BOX(text), detail);
        gtk_widget_set_hexpand(text, TRUE);
        GtkWidget* tag = gtk_label_new(release.value("tag_name", std::string()).c_str());
        gtk_widget_add_css_class(tag, "tag");
        gtk_box_append(GTK_BOX(box), text);
        gtk_box_append(GTK_BOX(box), tag);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
        gtk_list_box_append(GTK_LIST_BOX(app.list), row);

        app.manifests.push_back("https://github.com/" + app.repo + "/releases/download/" +
                                release.value("tag_name", std::string()) + "/game_installer.json");
    }
    append(app, "  " + std::to_string(app.manifests.size()) + " installable release(s)");
}

void on_pack(GtkButton*, gpointer user) {
    auto* app = static_cast<App*>(user);
    const std::string folder = entry_text(app->pack_folder);
    const std::string out = entry_text(app->pack_out);
    const std::string size = entry_text(app->pack_size);
    if (folder.empty() || out.empty()) {
        append(*app, "  pick a folder to pack and where the parts go");
        return;
    }
    run_child(*app, {"--pack", folder, out, size.empty() ? "2000" : size});
}

GtkWidget* labelled(GtkWidget* parent, const char* text, GtkWidget* widget) {
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget* label = gtk_label_new(text);
    gtk_widget_add_css_class(label, "section");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_box_append(GTK_BOX(box), label);
    gtk_box_append(GTK_BOX(box), widget);
    gtk_widget_set_hexpand(widget, TRUE);
    gtk_box_append(GTK_BOX(parent), box);
    return box;
}

}  // namespace

int run_gtk_window(const std::string& repo) {
    gtk_init();

    App app;
    app.repo = repo;

    GtkCssProvider* provider = gtk_css_provider_new();
    gtk_css_provider_load_from_string(provider, kCss);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
                                               GTK_STYLE_PROVIDER(provider),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    app.window = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(app.window), "Stream Game Installer");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 1180, 760);
    g_signal_connect_swapped(app.window, "close-request", G_CALLBACK(gtk_window_destroy), nullptr);

    GtkWidget* layout = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_set_margin_top(layout, 16);
    gtk_widget_set_margin_bottom(layout, 16);
    gtk_widget_set_margin_start(layout, 16);
    gtk_widget_set_margin_end(layout, 16);

    GtkWidget* heading = gtk_label_new("Stream Game Installer");
    gtk_widget_add_css_class(heading, "title");
    gtk_label_set_xalign(GTK_LABEL(heading), 0);
    gtk_box_append(GTK_BOX(layout), heading);

    GtkWidget* columns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_widget_set_vexpand(columns, TRUE);

    GtkWidget* left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_hexpand(left, TRUE);
    app.list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(app.list), GTK_SELECTION_SINGLE);
    gtk_widget_add_css_class(app.list, "background");
    g_signal_connect(app.list, "row-activated", G_CALLBACK(on_row_activated), &app);
    GtkWidget* scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), app.list);
    gtk_widget_set_vexpand(scroller, TRUE);
    gtk_box_append(GTK_BOX(left), scroller);

    GtkWidget* right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_size_request(right, 340, -1);
    app.folder = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.folder), "Install folder");
    labelled(right, "Install folder", app.folder);
    GtkWidget* buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* browse = gtk_button_new_with_label("Browse");
    GtkWidget* install = gtk_button_new_with_label("Install");
    gtk_widget_add_css_class(install, "primary");
    gtk_widget_set_hexpand(install, TRUE);
    g_signal_connect(browse, "clicked", G_CALLBACK(on_browse), &app);
    g_signal_connect(install, "clicked", G_CALLBACK(on_install), &app);
    gtk_box_append(GTK_BOX(buttons), browse);
    gtk_box_append(GTK_BOX(buttons), install);
    gtk_box_append(GTK_BOX(right), buttons);

    app.view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(app.view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(app.view), TRUE);
    app.buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app.view));
    GtkWidget* log_scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(log_scroller), app.view);
    gtk_widget_set_vexpand(log_scroller, TRUE);
    labelled(right, "Output", log_scroller);

    app.pack_folder = gtk_entry_new();
    app.pack_out = gtk_entry_new();
    app.pack_size = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.pack_folder), "Folder to pack");
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.pack_out), "Where the parts go");
    gtk_editable_set_text(GTK_EDITABLE(app.pack_size), "2000");
    labelled(right, "Pack a folder", app.pack_folder);
    labelled(right, "Output folder", app.pack_out);
    labelled(right, "Part size (MB)", app.pack_size);
    GtkWidget* pack_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* pack_pick = gtk_button_new_with_label("Browse");
    GtkWidget* pack_go = gtk_button_new_with_label("Pack");
    g_signal_connect(pack_pick, "clicked", G_CALLBACK(on_pack_folder), &app);
    g_signal_connect(pack_go, "clicked", G_CALLBACK(on_pack), &app);
    gtk_box_append(GTK_BOX(pack_row), pack_pick);
    gtk_box_append(GTK_BOX(pack_row), pack_go);
    gtk_box_append(GTK_BOX(right), pack_row);

    gtk_box_append(GTK_BOX(columns), left);
    gtk_box_append(GTK_BOX(columns), right);
    gtk_box_append(GTK_BOX(layout), columns);
    gtk_window_set_child(GTK_WINDOW(app.window), layout);

    load_releases(app);
    gtk_window_present(GTK_WINDOW(app.window));

    GMainLoop* loop = g_main_loop_new(nullptr, FALSE);
    g_signal_connect_swapped(app.window, "destroy", G_CALLBACK(g_main_loop_quit), loop);
    g_main_loop_run(loop);
    return 0;
}

#else

#include <string>

int run_gtk_window(const std::string&) { return -1; }

#endif  // HAVE_GTK4
