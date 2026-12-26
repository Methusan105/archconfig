#include <adwaita.h>
#include <string.h>

#define OVMF_CODE "/usr/share/edk2/x64/OVMF_CODE.4m.fd"
#define OVMF_VARS "/usr/share/edk2/x64/OVMF_VARS.4m.fd"
#define OVMF_VARS_TEMP "/tmp/qemu-iso-disk-launcher-OVMF_VARS.fd"
#define SPICE_PORT 5930

typedef struct {
    GtkWindow *window;
    AdwActionRow *os_row;
    AdwComboRow *disk_row;
    AdwComboRow *boot_row;
    AdwComboRow *controller_row;
    AdwEntryRow *iso_row;
    GtkWidget *browse_btn;
    AdwSpinRow *cores_row;
    AdwSpinRow *memory_row;
    AdwSwitchRow *kvm_row;
    AdwSwitchRow *snapshot_row;
    AdwSwitchRow *unmount_row;
    AdwSwitchRow *clipboard_row;
    AdwActionRow *clipboard_info;
    GtkTextBuffer *log;
    GtkWidget *launch_btn;
    GPtrArray *disk_paths;
    GSubprocess *proc;
    gboolean spice_viewer; // remote-viewer when TRUE, spicy otherwise
} App;

static App app;

static char *sh_quote(const char *value)
{
    GString *out = g_string_new("'");
    for (const char *p = value; *p; p++) {
        if (*p == '\'')
            g_string_append(out, "'\\''");
        else
            g_string_append_c(out, *p);
    }
    g_string_append_c(out, '\'');
    return g_string_free(out, FALSE);
}

static char *run_capture(const char *command)
{
    char *out = NULL;
    if (!g_spawn_command_line_sync(command, &out, NULL, NULL, NULL))
        return g_strdup("");
    return out;
}

static void append_log(const char *text)
{
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(app.log, &end);
    gtk_text_buffer_insert(app.log, &end, text, -1);
    gtk_text_buffer_insert(app.log, &end, "\n", -1);
}

typedef struct {
    GtkTextBuffer *buffer;
    char *text;
} LogMessage;

static gboolean append_log_idle(gpointer data)
{
    LogMessage *message = data;
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(message->buffer, &end);
    gtk_text_buffer_insert(message->buffer, &end, message->text, -1);
    g_free(message->text);
    g_free(message);
    return G_SOURCE_REMOVE;
}

static gpointer reader_thread(gpointer data)
{
    GInputStream *stream = data;
    char buffer[4096];
    gssize read;
    while ((read = g_input_stream_read(stream, buffer, sizeof buffer - 1, NULL, NULL)) > 0) {
        buffer[read] = 0;
        LogMessage *message = g_new0(LogMessage, 1);
        message->buffer = app.log;
        message->text = g_strdup(buffer);
        g_idle_add(append_log_idle, message);
    }
    return NULL;
}

static char *selected_disk(void)
{
    guint selected = adw_combo_row_get_selected(app.disk_row);
    if (selected == GTK_INVALID_LIST_POSITION || selected == 0 || selected - 1 >= app.disk_paths->len)
        return NULL;
    return g_strdup(g_ptr_array_index(app.disk_paths, selected - 1));
}

static void refresh_os(void)
{
    char *disk = selected_disk();
    if (!disk) {
        adw_action_row_set_subtitle(app.os_row, "No drive selected");
        return;
    }
    char *command = g_strdup_printf("lsblk -ln -o FSTYPE '%s'", disk);
    char *out = run_capture(command);
    g_free(command);
    gboolean ntfs = FALSE, ext = FALSE, vfat = FALSE;
    char **lines = g_strsplit(out, "\n", -1);
    for (char **line = lines; *line; line++) {
        if (strncmp(*line, "ntfs", 4) == 0 || strncmp(*line, "fuseblk", 7) == 0)
            ntfs = TRUE;
        if (strncmp(*line, "ext", 3) == 0 || strncmp(*line, "btrfs", 5) == 0 || strncmp(*line, "xfs", 3) == 0)
            ext = TRUE;
        if (strncmp(*line, "vfat", 4) == 0)
            vfat = TRUE;
    }
    g_strfreev(lines);
    g_free(out);
    g_free(disk);

    const char *label = "Raw Partition / Unknown FS";
    if (ntfs && ext)
        label = "Dual Boot (Windows / Linux)";
    else if (ntfs)
        label = "Windows OS (NTFS/EFI)";
    else if (ext)
        label = "Linux Installation";
    else if (vfat)
        label = "EFI / FAT partition";
    adw_action_row_set_subtitle(app.os_row, label);
}

static void update_boot_ui(void)
{
    gboolean iso = adw_combo_row_get_selected(app.boot_row) == 0;
    gtk_widget_set_sensitive(GTK_WIDGET(app.iso_row), iso);
    gtk_widget_set_sensitive(app.browse_btn, iso);
}

static void on_disk_changed(GObject *object, GParamSpec *pspec, gpointer data)
{
    (void)object;
    (void)pspec;
    (void)data;
    refresh_os();
}

static void on_boot_changed(GObject *object, GParamSpec *pspec, gpointer data)
{
    (void)object;
    (void)pspec;
    (void)data;
    update_boot_ui();
}

static void on_iso_chosen(GObject *source, GAsyncResult *result, gpointer data);

static void on_browse(GtkButton *button, gpointer data)
{
    (void)button;
    (void)data;
    GtkFileDialog *dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, "Select ISO Image");
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "ISO Files (*.iso)");
    gtk_file_filter_add_pattern(filter, "*.iso");
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, filter);
    gtk_file_dialog_set_filters(dialog, G_LIST_MODEL(filters));
    gtk_file_dialog_open(dialog, app.window, NULL, on_iso_chosen, NULL);
}

static void show_error(const char *heading, const char *body)
{
    AdwDialog *dialog = adw_alert_dialog_new(heading, body);
    adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "ok", "OK");
    adw_dialog_present(dialog, GTK_WIDGET(app.window));
}

static void on_iso_chosen(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)data;
    GFile *file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
    if (!file)
        return;
    char *path = g_file_get_path(file);
    g_object_unref(file);
    if (path) {
        gtk_editable_set_text(GTK_EDITABLE(app.iso_row), path);
        adw_combo_row_set_selected(app.boot_row, 0);
        g_free(path);
    }
}

static void on_process_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)data;
    GError *error = NULL;
    g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error);
    if (error) {
        char *message = g_strdup_printf("QEMU process exited (Code 1): %s", error->message);
        append_log(message);
        g_free(message);
        g_error_free(error);
    } else {
        int code = g_subprocess_get_exit_status(G_SUBPROCESS(source));
        char *message = g_strdup_printf("QEMU process exited (Code %d)", code);
        append_log(message);
        g_free(message);
    }
    g_object_unref(app.proc);
    app.proc = NULL;
    gtk_widget_set_sensitive(app.launch_btn, TRUE);
}

static gboolean on_start_viewer(gpointer data);

static void do_launch(void);

static void on_risk_response(AdwAlertDialog *dialog, const char *response, gpointer data)
{
    (void)dialog;
    (void)data;
    if (g_strcmp0(response, "go") == 0)
        do_launch();
}

static void on_launch(GtkButton *button, gpointer data)
{
    (void)button;
    (void)data;
    gboolean boot_iso = adw_combo_row_get_selected(app.boot_row) == 0;
    char *disk = selected_disk();
    const char *iso = gtk_editable_get_text(GTK_EDITABLE(app.iso_row));

    if (boot_iso && (!iso || !*iso || !g_file_test(iso, G_FILE_TEST_IS_REGULAR))) {
        show_error("Selection Error", "Please select a valid ISO file.");
        g_free(disk);
        return;
    }
    if (!boot_iso && !disk) {
        show_error("Selection Error", "Please select a target drive to boot from.");
        g_free(disk);
        return;
    }
    if (!adw_switch_row_get_active(app.snapshot_row) && disk) {
        AdwDialog *dialog = adw_alert_dialog_new("Critical Risk",
            "Direct write access granted to live host disk without snapshot mode! Proceed?");
        adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "go", "Proceed", NULL);
        g_signal_connect(dialog, "response", G_CALLBACK(on_risk_response), NULL);
        adw_dialog_present(dialog, GTK_WIDGET(app.window));
        g_free(disk);
        return;
    }
    g_free(disk);
    do_launch();
}

static void do_launch(void)
{
    gboolean boot_iso = adw_combo_row_get_selected(app.boot_row) == 0;
    char *disk = selected_disk();
    const char *iso = gtk_editable_get_text(GTK_EDITABLE(app.iso_row));
    gboolean snapshot = adw_switch_row_get_active(app.snapshot_row);
    gboolean clipboard = adw_switch_row_get_active(app.clipboard_row);

    GPtrArray *args = g_ptr_array_new_with_free_func(g_free);
    if (adw_switch_row_get_active(app.kvm_row)) {
        g_ptr_array_add(args, g_strdup("-enable-kvm"));
        g_ptr_array_add(args, g_strdup("-cpu"));
        g_ptr_array_add(args, g_strdup("host"));
    } else {
        g_ptr_array_add(args, g_strdup("-cpu"));
        g_ptr_array_add(args, g_strdup("max"));
    }
    g_ptr_array_add(args, g_strdup("-smp"));
    g_ptr_array_add(args, g_strdup_printf("%d", (int)adw_spin_row_get_value(app.cores_row)));
    g_ptr_array_add(args, g_strdup("-m"));
    g_ptr_array_add(args, g_strdup_printf("%dG", (int)adw_spin_row_get_value(app.memory_row)));
    g_ptr_array_add(args, g_strdup("-drive"));
    g_ptr_array_add(args, g_strdup_printf("if=pflash,format=raw,readonly=on,file=%s", OVMF_CODE));
    g_ptr_array_add(args, g_strdup("-drive"));
    g_ptr_array_add(args, g_strdup_printf("if=pflash,format=raw,file=%s", OVMF_VARS_TEMP));

    if (disk) {
        GString *drive = g_string_new(NULL);
        g_string_append_printf(drive, "file=%s,format=raw,if=none,id=disk0", disk);
        if (snapshot)
            g_string_append(drive, ",snapshot=on");
        g_ptr_array_add(args, g_strdup("-drive"));
        g_ptr_array_add(args, g_strdup(drive->str));
        g_string_free(drive, TRUE);
        guint controller = adw_combo_row_get_selected(app.controller_row);
        if (controller == 0) {
            g_ptr_array_add(args, g_strdup("-device"));
            g_ptr_array_add(args, g_strdup("nvme,drive=disk0,serial=deadbeef"));
        } else if (controller == 1) {
            g_ptr_array_add(args, g_strdup("-device"));
            g_ptr_array_add(args, g_strdup("ahci,id=ahci0"));
            g_ptr_array_add(args, g_strdup("-device"));
            g_ptr_array_add(args, g_strdup("ide-hd,drive=disk0,bus=ahci0.0"));
        } else {
            g_ptr_array_add(args, g_strdup("-device"));
            g_ptr_array_add(args, g_strdup("virtio-blk-pci,drive=disk0"));
        }
    }
    if (boot_iso) {
        g_ptr_array_add(args, g_strdup("-drive"));
        g_ptr_array_add(args, g_strdup_printf("file=%s,media=cdrom,if=ide", iso));
    }
    g_ptr_array_add(args, g_strdup("-boot"));
    g_ptr_array_add(args, g_strdup(boot_iso ? "order=d,menu=on" : "order=c,menu=on"));

    if (clipboard) {
        g_ptr_array_add(args, g_strdup("-spice"));
        g_ptr_array_add(args, g_strdup_printf("port=%d,disable-ticketing=on", SPICE_PORT));
        g_ptr_array_add(args, g_strdup("-device"));
        g_ptr_array_add(args, g_strdup("virtio-serial-pci"));
        g_ptr_array_add(args, g_strdup("-chardev"));
        g_ptr_array_add(args, g_strdup("spicevmc,id=vdagent,name=vdagent"));
        g_ptr_array_add(args, g_strdup("-device"));
        g_ptr_array_add(args, g_strdup("virtserialport,chardev=vdagent,name=com.redhat.spice.0"));
        g_ptr_array_add(args, g_strdup("-display"));
        g_ptr_array_add(args, g_strdup("none"));
    }

    GString *script = g_string_new("set -e\n");
    if (adw_switch_row_get_active(app.unmount_row) && disk) {
        char *qdisk = sh_quote(disk);
        g_string_append_printf(script,
            "for p in $(lsblk -ln -o PATH %s | tail -n +2); do umount \"$p\" 2>/dev/null || true; done\n",
            qdisk);
        g_free(qdisk);
    }
    {
        char *qcode = sh_quote(OVMF_VARS);
        char *qtemp = sh_quote(OVMF_VARS_TEMP);
        g_string_append_printf(script, "cp -f %s %s\n", qcode, qtemp);
        g_free(qcode);
        g_free(qtemp);
    }
    const char *vars[] = {"DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", NULL};
    for (int i = 0; vars[i]; i++) {
        const char *value = getenv(vars[i]);
        if (value && *value) {
            char *quoted = sh_quote(value);
            g_string_append_printf(script, "export %s=%s\n", vars[i], quoted);
            g_free(quoted);
        }
    }
    {
        char *qbin = sh_quote("qemu-system-x86_64");
        g_string_append_printf(script, "exec %s", qbin);
        g_free(qbin);
        for (guint i = 0; i < args->len; i++) {
            char *q = sh_quote(g_ptr_array_index(args, i));
            g_string_append_printf(script, " %s", q);
            g_free(q);
        }
        g_string_append_c(script, '\n');
    }
    g_ptr_array_free(args, TRUE);
    g_free(disk);

    GSubprocessLauncher *launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
    GError *error = NULL;
    GSubprocess *proc = g_subprocess_launcher_spawn(launcher, &error,
        "pkexec", "sh", "-c", script->str, NULL);
    g_string_free(script, TRUE);
    g_object_unref(launcher);
    if (!proc) {
        char *message = g_strdup_printf("Could not start pkexec: %s", error ? error->message : "unknown error");
        show_error("Launch failed", message);
        g_free(message);
        if (error)
            g_error_free(error);
        return;
    }
    app.proc = proc;
    gtk_widget_set_sensitive(app.launch_btn, FALSE);
    append_log("Elevating permissions & launching QEMU...");
    GInputStream *out = g_subprocess_get_stdout_pipe(proc);
    g_thread_new("qemu-log", reader_thread, out);
    if (clipboard)
        g_timeout_add(1500, on_start_viewer, NULL);
    g_subprocess_wait_async(proc, NULL, on_process_done, NULL);
}

static gboolean on_start_viewer(gpointer data)
{
    (void)data;
    GString *command = g_string_new(NULL);
    if (app.spice_viewer)
        g_string_append_printf(command, "remote-viewer spice://127.0.0.1:%d", SPICE_PORT);
    else
        g_string_append_printf(command, "spicy -h 127.0.0.1 -p %d", SPICE_PORT);
    char *argv[] = {"/bin/sh", "-c", command->str, NULL};
    g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
        NULL, NULL, NULL, NULL);
    g_string_free(command, TRUE);
    return G_SOURCE_REMOVE;
}

static AdwSwitchRow *switch_row(const char *title, gboolean active)
{
    AdwSwitchRow *row = ADW_SWITCH_ROW(adw_switch_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    adw_switch_row_set_active(row, active);
    return row;
}

static AdwSpinRow *spin_row(const char *title, double low, double high, double value)
{
    AdwSpinRow *row = ADW_SPIN_ROW(adw_spin_row_new_with_range(low, high, 1));
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    adw_spin_row_set_value(row, value);
    return row;
}

static AdwComboRow *combo_row(const char *title, const char *const *items)
{
    AdwComboRow *row = ADW_COMBO_ROW(adw_combo_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    GtkStringList *list = gtk_string_list_new(items);
    adw_combo_row_set_model(row, G_LIST_MODEL(list));
    return row;
}

static void on_activate(GtkApplication *application, gpointer data)
{
    (void)data;
    app.disk_paths = g_ptr_array_new_with_free_func(g_free);

    GtkStringList *disk_names = gtk_string_list_new(NULL);
    gtk_string_list_append(disk_names, "No drive selected");
    char *lsblk = run_capture("lsblk -dn -o PATH,SIZE,MODEL");
    char **lines = g_strsplit(lsblk, "\n", -1);
    for (char **line = lines; *line; line++) {
        char *trimmed = g_strstrip(*line);
        if (strncmp(trimmed, "/dev/", 5) != 0)
            continue;
        char *copy = g_strdup(trimmed);
        char *path = strtok(copy, " ");
        char *size = strtok(NULL, " ");
        char *model = strtok(NULL, "");
        char *label = g_strdup_printf("%s  (%s %s)", path, size ? size : "", model ? model : "");
        g_ptr_array_add(app.disk_paths, g_strdup(path));
        gtk_string_list_append(disk_names, label);
        g_free(label);
        g_free(copy);
    }
    g_strfreev(lines);
    g_free(lsblk);

    app.window = GTK_WINDOW(adw_application_window_new(GTK_APPLICATION(application)));
    gtk_window_set_title(app.window, "QEMU ISO/Disk Launcher");
    gtk_window_set_default_size(app.window, 760, 820);

    AdwToolbarView *toolbar = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
    app.launch_btn = gtk_button_new_with_label("Launch QEMU Environment");
    gtk_widget_add_css_class(app.launch_btn, "suggested-action");
    AdwHeaderBar *header = ADW_HEADER_BAR(adw_header_bar_new());
    adw_header_bar_pack_end(header, app.launch_btn);
    adw_toolbar_view_add_top_bar(toolbar, GTK_WIDGET(header));
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(app.window), GTK_WIDGET(toolbar));

    AdwPreferencesPage *page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
    adw_toolbar_view_set_content(toolbar, GTK_WIDGET(page));

    AdwPreferencesGroup *target = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(target, "Target Disk &amp; Detected OS");
    app.disk_row = ADW_COMBO_ROW(adw_combo_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(app.disk_row), "Target drive");
    adw_combo_row_set_model(app.disk_row, G_LIST_MODEL(disk_names));
    g_signal_connect(app.disk_row, "notify::selected", G_CALLBACK(on_disk_changed), NULL);
    adw_preferences_group_add(target, GTK_WIDGET(app.disk_row));
    app.os_row = ADW_ACTION_ROW(adw_action_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(app.os_row), "Detected OS");
    adw_action_row_set_subtitle(app.os_row, "Scanning...");
    adw_preferences_group_add(target, GTK_WIDGET(app.os_row));
    adw_preferences_page_add(page, target);

    AdwPreferencesGroup *source = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(source, "Boot Source");
    const char *boot_items[] = {"Boot from ISO Image", "Boot from Detected OS / Target Disk", NULL};
    app.boot_row = combo_row("Boot source", boot_items);
    g_signal_connect(app.boot_row, "notify::selected", G_CALLBACK(on_boot_changed), NULL);
    adw_preferences_group_add(source, GTK_WIDGET(app.boot_row));
    app.iso_row = ADW_ENTRY_ROW(adw_entry_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(app.iso_row), "ISO image");
    gtk_editable_set_text(GTK_EDITABLE(app.iso_row), "");
    adw_preferences_group_add(source, GTK_WIDGET(app.iso_row));
    app.browse_btn = gtk_button_new_with_label("Browse...");
    gtk_widget_set_valign(app.browse_btn, GTK_ALIGN_CENTER);
    g_signal_connect(app.browse_btn, "clicked", G_CALLBACK(on_browse), NULL);
    AdwActionRow *browse_row = ADW_ACTION_ROW(adw_action_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(browse_row), "Choose the ISO file");
    adw_action_row_add_suffix(browse_row, app.browse_btn);
    adw_preferences_group_add(source, GTK_WIDGET(browse_row));
    adw_preferences_page_add(page, source);

    AdwPreferencesGroup *controller = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(controller, "Interface Controller");
    const char *controller_items[] = {
        "NVMe — Windows 10/11 native support",
        "SATA/AHCI — Universal compatibility",
        "VirtIO — Fast performance (requires guest drivers)",
        NULL
    };
    app.controller_row = combo_row("Guest controller", controller_items);
    adw_preferences_group_add(controller, GTK_WIDGET(app.controller_row));
    adw_preferences_page_add(page, controller);

    AdwPreferencesGroup *resources = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(resources, "Resources");
    app.cores_row = spin_row("CPU Cores", 1, 64, 4);
    adw_preferences_group_add(resources, GTK_WIDGET(app.cores_row));
    app.memory_row = spin_row("Memory Allocated (GB)", 1, 512, 8);
    adw_preferences_group_add(resources, GTK_WIDGET(app.memory_row));
    adw_preferences_page_add(page, resources);

    AdwPreferencesGroup *options = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(options, "Execution Options");
    app.kvm_row = switch_row("Enable KVM hardware acceleration", TRUE);
    adw_preferences_group_add(options, GTK_WIDGET(app.kvm_row));
    app.snapshot_row = switch_row("Snapshot mode (protect target drive from physical writes)", FALSE);
    adw_preferences_group_add(options, GTK_WIDGET(app.snapshot_row));
    app.unmount_row = switch_row("Unmount active partitions prior to VM boot", TRUE);
    adw_preferences_group_add(options, GTK_WIDGET(app.unmount_row));
    app.clipboard_row = switch_row("Shared clipboard with the guest (SPICE)", FALSE);
    adw_preferences_group_add(options, GTK_WIDGET(app.clipboard_row));

    char *remote_viewer = g_find_program_in_path("remote-viewer");
    char *spicy = g_find_program_in_path("spicy");
    app.spice_viewer = remote_viewer != NULL;
    app.clipboard_info = ADW_ACTION_ROW(adw_action_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(app.clipboard_info), "Clipboard");
    if (!remote_viewer && !spicy) {
        adw_switch_row_set_active(app.clipboard_row, FALSE);
        gtk_widget_set_sensitive(GTK_WIDGET(app.clipboard_row), FALSE);
        adw_action_row_set_subtitle(app.clipboard_info,
            "Install spice-gtk (sudo pacman -S spice-gtk) first. The guest also needs spice-vdagent (spice-guest-tools on Windows).");
    } else {
        adw_action_row_set_subtitle(app.clipboard_info,
            "Opens the SPICE viewer for the display; the guest needs spice-vdagent (spice-guest-tools on Windows).");
    }
    adw_preferences_group_add(options, GTK_WIDGET(app.clipboard_info));
    adw_preferences_page_add(page, options);
    g_free(remote_viewer);
    g_free(spicy);

    AdwPreferencesGroup *log_group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(log_group, "Execution Log");
    GtkWidget *scrolled = gtk_scrolled_window_new();
    gtk_widget_set_size_request(scrolled, -1, 160);
    GtkWidget *view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 8);
    app.log = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), view);
    gtk_widget_add_css_class(scrolled, "card");
    adw_preferences_group_add(log_group, scrolled);
    adw_preferences_page_add(page, log_group);

    g_signal_connect(app.launch_btn, "clicked", G_CALLBACK(on_launch), NULL);
    refresh_os();
    update_boot_ui();

    gtk_window_present(app.window);
}

int main(int argc, char **argv)
{
    AdwApplication *application = adw_application_new("io.github.methusan.QemuLauncher", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(application, "activate", G_CALLBACK(on_activate), NULL);
    int status = g_application_run(G_APPLICATION(application), argc, argv);
    g_object_unref(application);
    return status;
}
