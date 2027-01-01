#include "settings_view.hpp"

#include "autostart.hpp"
#include "daemon_client.hpp"
#include "prefs.hpp"
#include "tray.hpp"
#include "ui_util.hpp"

#include <set>
#include <string>
#include <tether/i18n.hpp>
#include <tether/service.hpp>
#include <vector>

namespace tether::ui {

    namespace {

        struct SettingsState {
            GtkWidget* window = nullptr;

            // No iPhone bonded means every daemon-backed row below is dead.
            GtkWidget* lbl_bt_hint = nullptr;

            GtkWidget* sw_autostart = nullptr;
            GtkWidget* sw_autostart_tray = nullptr;
            GtkWidget* row_autostart_tray = nullptr;
            GtkWidget* sw_tray = nullptr;
            GtkWidget* cmb_tray_icon = nullptr;

            GtkWidget* row_ancs = nullptr;
            GtkWidget* sw_ancs = nullptr;
            GtkWidget* row_content = nullptr;
            GtkWidget* sw_content = nullptr;
            GtkWidget* row_app_icons = nullptr;
            GtkWidget* sw_app_icons = nullptr;

            GtkWidget* sw_popups = nullptr;
            GtkWidget* row_previews = nullptr;
            GtkWidget* sw_previews = nullptr;
            GtkWidget* row_dismiss_clears = nullptr;
            GtkWidget* sw_dismiss_clears = nullptr;
            GtkWidget* list_popups = nullptr;
            std::vector<GtkWidget*> muted_rows;
            nlohmann::json muted_apps = nlohmann::json::array();

            GtkWidget* row_retention = nullptr;
            GtkWidget* cmb_retention = nullptr;
            GtkWidget* lbl_keyring = nullptr;
            GtkWidget* sw_hide_unknown = nullptr;
            GtkWidget* sw_mark_read = nullptr;

            GtkWidget* sw_last_name = nullptr;

            GtkWidget* row_calls = nullptr;
            GtkWidget* sw_calls = nullptr;
            GtkWidget* sw_phone_audio = nullptr;

            GtkWidget* sw_lock_away = nullptr;
            GtkWidget* sw_clipboard_share = nullptr;

            GtkWidget* cmb_lan_scope = nullptr;
            GtkWidget* list_networks = nullptr;
            std::vector<GtkWidget*> network_rows;
            nlohmann::json networks = nlohmann::json::array();

            nlohmann::json bt_status = nlohmann::json::object();
        };

        SettingsState g_settings;

        // A titled row: description under the title, control on the right.
        GtkWidget* add_row(GtkWidget* list, const std::string& title, const std::string& subtitle, GtkWidget* control) {
            GtkWidget* row = gtk_list_box_row_new();
            gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
            gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);

            GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            gtk_container_set_border_width(GTK_CONTAINER(box), 10);

            GtkWidget* text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
            GtkWidget* title_label = gtk_label_new(title.c_str());
            style(title_label, "tether-setting-title");
            gtk_label_set_line_wrap(GTK_LABEL(title_label), TRUE);
            gtk_label_set_line_wrap_mode(GTK_LABEL(title_label), PANGO_WRAP_WORD_CHAR);
            gtk_label_set_max_width_chars(GTK_LABEL(title_label), 42);
            gtk_label_set_xalign(GTK_LABEL(title_label), 0.0);
            gtk_box_pack_start(GTK_BOX(text), title_label, FALSE, FALSE, 0);
            // Lets screen readers name the control after the row title.
            gtk_label_set_mnemonic_widget(GTK_LABEL(title_label), control);
            if (!subtitle.empty()) {
                atk_object_set_description(gtk_widget_get_accessible(control), subtitle.c_str());
                GtkWidget* subtitle_label = gtk_label_new(subtitle.c_str());
                gtk_label_set_xalign(GTK_LABEL(subtitle_label), 0.0);
                gtk_label_set_line_wrap(GTK_LABEL(subtitle_label), TRUE);
                gtk_label_set_max_width_chars(GTK_LABEL(subtitle_label), 46);
                gtk_style_context_add_class(gtk_widget_get_style_context(subtitle_label), "muted");
                gtk_box_pack_start(GTK_BOX(text), subtitle_label, FALSE, FALSE, 0);
            }
            gtk_box_pack_start(GTK_BOX(box), text, TRUE, TRUE, 0);

            gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
            gtk_box_pack_end(GTK_BOX(box), control, FALSE, FALSE, 0);

            gtk_container_add(GTK_CONTAINER(row), box);
            gtk_container_add(GTK_CONTAINER(list), row);
            return row;
        }

        // Heading, optional one-line explanation, and the framed list the rows go in.
        GtkWidget* add_group(GtkWidget* column, const std::string& heading, const std::string& description) {
            GtkWidget* heading_label = gtk_label_new(nullptr);
            style(heading_label, "tether-settings-heading");
            gtk_label_set_xalign(GTK_LABEL(heading_label), 0.0);
            set_markup(heading_label, "<b>" + escape_markup(heading) + "</b>");
            gtk_widget_set_margin_top(heading_label, 8);
            gtk_box_pack_start(GTK_BOX(column), heading_label, FALSE, FALSE, 0);

            if (!description.empty()) {
                GtkWidget* description_label = gtk_label_new(description.c_str());
                gtk_label_set_xalign(GTK_LABEL(description_label), 0.0);
                gtk_label_set_line_wrap(GTK_LABEL(description_label), TRUE);
                gtk_style_context_add_class(gtk_widget_get_style_context(description_label), "muted");
                gtk_box_pack_start(GTK_BOX(column), description_label, FALSE, FALSE, 0);
            }

            GtkWidget* list = gtk_list_box_new();
            gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
            gtk_style_context_add_class(gtk_widget_get_style_context(list), "frame");
            gtk_box_pack_start(GTK_BOX(column), list, FALSE, FALSE, 0);
            return list;
        }

        GtkWidget* new_switch() {
            GtkWidget* widget = gtk_switch_new();
            gtk_widget_set_halign(widget, GTK_ALIGN_END);
            return widget;
        }

        void on_tray_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            tray_set_close_to_tray(gtk_switch_get_active(widget) == TRUE);
        }

        void on_tray_icon_changed(GtkComboBox* combo, gpointer) {
            if (const gchar* id = gtk_combo_box_get_active_id(combo)) {
                prefs()["tray_icon"] = std::string(id);
                prefs_save();
            }
        }

        void on_ancs_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "bt_set_ancs"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_content_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "bt_set_ancs_content"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_app_icons_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "bt_set_app_icons"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_popups_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "set_desktop_popups"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_previews_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "set_popup_previews"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_dismiss_clears_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "set_dismiss_clears_phone"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_clipboard_share_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "set_clipboard_auto_share"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_hide_unknown_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "set_hide_unknown_senders"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_mark_read_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "set_mark_read_on_phone"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_unmute_clicked(GtkButton* button, gpointer) {
            const auto* app_id = static_cast<const char*>(g_object_get_data(G_OBJECT(button), "app_id"));
            daemon_send({{"command", "bt_mute_app"}, {"app_id", app_id}, {"muted", false}});
            gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
        }

        void on_lan_scope_changed(GtkComboBox* combo, gpointer) {
            if (const gchar* id = gtk_combo_box_get_active_id(combo))
                daemon_send({{"command", "set_lan_scope"}, {"scope", id}});
        }

        void on_network_clicked(GtkButton* button, gpointer) {
            const auto* key = static_cast<const char*>(g_object_get_data(G_OBJECT(button), "key"));
            const auto* command = static_cast<const char*>(g_object_get_data(G_OBJECT(button), "command"));
            daemon_send({{"command", command}, {"key", key}});
            gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
        }

        // Current networks with Trust or Hide, then saved ones this computer is not on with Forget.
        void update_network_rows(const nlohmann::json& status) {
            const nlohmann::json snapshot = {status.value("lan_scope", "trusted"),
                                             status.value("lan_networks", nlohmann::json::array()),
                                             status.value("trusted_networks", nlohmann::json::array())};
            if (snapshot == g_settings.networks)
                return;
            g_settings.networks = snapshot;
            for (GtkWidget* row : g_settings.network_rows)
                gtk_widget_destroy(row);
            g_settings.network_rows.clear();

            if (snapshot[0] == "off")
                return;
            const bool trust_all = snapshot[0] == "all";
            std::set<std::string> current;
            const auto add = [](const std::string& key,
                                const std::string& title,
                                const std::string& subtitle,
                                const char* label,
                                const char* command) {
                GtkWidget* button = gtk_button_new_with_label(label);
                g_object_set_data_full(G_OBJECT(button), "key", g_strdup(key.c_str()), g_free);
                g_object_set_data(G_OBJECT(button), "command", const_cast<char*>(command));
                g_signal_connect(button, "clicked", G_CALLBACK(on_network_clicked), nullptr);
                GtkWidget* row = add_row(g_settings.list_networks, title, subtitle, button);
                gtk_widget_show_all(row);
                g_settings.network_rows.push_back(row);
            };
            for (const auto& net : snapshot[1]) {
                const std::string key = net.value("key", "");
                current.insert(key);
                if (trust_all)
                    continue;
                const bool trusted = net.value("trusted", false);
                add(key,
                    net.value("name", key),
                    trusted ? _("Connected · Tether is shown") : _("Connected · Tether is hidden"),
                    trusted ? _("Hide") : _("Trust"),
                    trusted ? "untrust_network" : "trust_network");
            }
            for (const auto& net : snapshot[2]) {
                const std::string key = net.value("key", "");
                if (!current.contains(key))
                    add(key, net.value("name", key), _("Trusted"), _("Forget"), "untrust_network");
            }
        }

        // One row per muted iPhone app, below the popup switches.
        void update_muted_rows(const nlohmann::json& muted) {
            if (muted == g_settings.muted_apps)
                return;
            g_settings.muted_apps = muted;
            for (GtkWidget* row : g_settings.muted_rows)
                gtk_widget_destroy(row);
            g_settings.muted_rows.clear();
            for (const auto& app : muted) {
                const std::string app_id = app.value("app_id", "");
                const std::string name = app.value("app_name", app_id);
                GtkWidget* unmute = gtk_button_new_with_label(_("Unmute"));
                g_object_set_data_full(G_OBJECT(unmute), "app_id", g_strdup(app_id.c_str()), g_free);
                g_signal_connect(unmute, "clicked", G_CALLBACK(on_unmute_clicked), nullptr);
                GtkWidget* row = add_row(g_settings.list_popups, name, _("Popups muted"), unmute);
                gtk_widget_show_all(row);
                g_settings.muted_rows.push_back(row);
            }
        }

        void on_last_name_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send(
                {{"command", "bt_set_contacts_by_last_name"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_calls_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "bt_set_calls"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_phone_audio_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "bt_set_phone_audio"},
                         {"route", gtk_switch_get_active(widget) == TRUE ? "here" : "phone"}});
        }

        void on_lock_away_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            daemon_send({{"command", "bt_set_lock_on_away"}, {"enabled", gtk_switch_get_active(widget) == TRUE}});
        }

        void on_retention_changed(GtkComboBox* combo, gpointer) {
            if (const gchar* id = gtk_combo_box_get_active_id(combo))
                daemon_send({{"command", "bt_set_retention"}, {"retention", id}});
        }

        // Block the change handler while reflecting saved state in the switch.
        void set_switch(GtkWidget* widget, gpointer handler, bool active) {
            g_signal_handlers_block_by_func(widget, handler, nullptr);
            gtk_switch_set_active(GTK_SWITCH(widget), active ? TRUE : FALSE);
            g_signal_handlers_unblock_by_func(widget, handler, nullptr);
        }

        void set_combo(GtkWidget* widget, gpointer handler, const std::string& id) {
            g_signal_handlers_block_by_func(widget, handler, nullptr);
            gtk_combo_box_set_active_id(GTK_COMBO_BOX(widget), id.c_str());
            g_signal_handlers_unblock_by_func(widget, handler, nullptr);
        }

        void on_autostart_toggled(GtkSwitch* widget, GParamSpec*, gpointer);

        void sync_autostart_switches(AutostartSettings settings) {
            const auto handler = reinterpret_cast<gpointer>(on_autostart_toggled);
            set_switch(g_settings.sw_autostart, handler, settings.enabled);
            set_switch(g_settings.sw_autostart_tray, handler, settings.start_in_tray);
            gtk_widget_set_sensitive(g_settings.row_autostart_tray, settings.enabled);
        }

        void on_autostart_toggled(GtkSwitch* widget, GParamSpec*, gpointer) {
            const auto saved = read_autostart_settings();
            auto settings = saved;
            const bool active = gtk_switch_get_active(widget) == TRUE;
            if (GTK_WIDGET(widget) == g_settings.sw_autostart)
                settings.enabled = active;
            else
                settings.start_in_tray = active;
            if (settings.enabled == saved.enabled && settings.start_in_tray == saved.start_in_tray)
                return;

            GError* error = nullptr;
            if (write_autostart_settings(settings, &error)) {
                sync_autostart_switches(settings);
                return;
            }

            sync_autostart_switches(saved);
            GtkWidget* dialog =
                gtk_message_dialog_new(GTK_WINDOW(g_settings.window),
                                       GtkDialogFlags(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                                       GTK_MESSAGE_ERROR,
                                       GTK_BUTTONS_CLOSE,
                                       "%s",
                                       _("Could not update autostart settings."));
            gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", error->message);
            g_error_free(error);
            g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
            gtk_widget_show(dialog);
        }

        void sync_from_status() {
            const nlohmann::json& status = g_settings.bt_status;
            const bool available = status.value("available", false);
            const bool bonded = !status.value("device_address", std::string()).empty();
            const bool bt_on = status.value("enabled", true);
            const bool ancs_on = status.value("ancs_enabled", true);
            const bool usable = available && bonded && bt_on;

            gtk_widget_set_visible(g_settings.lbl_bt_hint, !available || !bonded);

            gtk_widget_set_sensitive(g_settings.row_ancs, usable);
            gtk_widget_set_sensitive(g_settings.row_content, usable && ancs_on);
            gtk_widget_set_sensitive(g_settings.row_app_icons, usable && ancs_on);
            gtk_widget_set_sensitive(g_settings.row_retention, available && bonded);
            gtk_widget_set_sensitive(g_settings.row_calls, usable);

            set_switch(g_settings.sw_ancs, reinterpret_cast<gpointer>(on_ancs_toggled), ancs_on);
            set_switch(g_settings.sw_content,
                       reinterpret_cast<gpointer>(on_content_toggled),
                       status.value("ancs_content_enabled", true));
            set_switch(g_settings.sw_app_icons,
                       reinterpret_cast<gpointer>(on_app_icons_toggled),
                       status.value("app_icons_enabled", false));
            set_switch(g_settings.sw_calls,
                       reinterpret_cast<gpointer>(on_calls_toggled),
                       status.value("calls_enabled", false));

            // The live route wins, so a change made on the iPhone shows here too.
            const std::string route = status.value("phone_audio_route", "unavailable");
            set_switch(g_settings.sw_phone_audio,
                       reinterpret_cast<gpointer>(on_phone_audio_toggled),
                       route == "unavailable" ? status.value("phone_audio", "auto") == "here" : route == "here");

            // Popups cover Wi-Fi file transfers too, so this one never depends on a bond.
            const bool popups_on = status.value("desktop_popups_enabled", true);
            set_switch(g_settings.sw_popups, reinterpret_cast<gpointer>(on_popups_toggled), popups_on);
            gtk_widget_set_sensitive(g_settings.row_previews, popups_on);
            set_switch(g_settings.sw_previews,
                       reinterpret_cast<gpointer>(on_previews_toggled),
                       status.value("popup_previews_enabled", true));
            // Only mirrored iPhone popups can be cleared there.
            gtk_widget_set_sensitive(g_settings.row_dismiss_clears, popups_on && usable && ancs_on);
            set_switch(g_settings.sw_dismiss_clears,
                       reinterpret_cast<gpointer>(on_dismiss_clears_toggled),
                       status.value("dismiss_clears_phone", true));
            update_muted_rows(status.value("muted_apps", nlohmann::json::array()));

            set_switch(g_settings.sw_lock_away,
                       reinterpret_cast<gpointer>(on_lock_away_toggled),
                       status.value("lock_on_away", false));
            set_switch(g_settings.sw_clipboard_share,
                       reinterpret_cast<gpointer>(on_clipboard_share_toggled),
                       status.value("clipboard_auto_share", true));

            set_combo(g_settings.cmb_lan_scope,
                      reinterpret_cast<gpointer>(on_lan_scope_changed),
                      status.value("lan_scope", "trusted"));
            update_network_rows(status);

            set_switch(g_settings.sw_hide_unknown,
                       reinterpret_cast<gpointer>(on_hide_unknown_toggled),
                       status.value("hide_unknown_senders", false));

            set_switch(g_settings.sw_mark_read,
                       reinterpret_cast<gpointer>(on_mark_read_toggled),
                       status.value("mark_read_on_phone", true));

            set_switch(g_settings.sw_last_name,
                       reinterpret_cast<gpointer>(on_last_name_toggled),
                       status.value("contacts_by_last_name", false));

            const std::string retention = status.value("retention", "encrypted");
            set_combo(g_settings.cmb_retention, reinterpret_cast<gpointer>(on_retention_changed), retention);

            gtk_widget_set_visible(g_settings.lbl_keyring,
                                   retention == "encrypted" && !status.value("retention_ready", true));
        }

        void build_window() {
            GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
            gtk_style_context_add_class(gtk_widget_get_style_context(window), "tether-settings");
            g_settings.window = window;
            gtk_window_set_title(GTK_WINDOW(window), _("Settings"));
            GtkWidget* header = gtk_header_bar_new();
            gtk_header_bar_set_title(GTK_HEADER_BAR(header), _("Settings"));
            gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
            gtk_window_set_titlebar(GTK_WINDOW(window), header);
            gtk_window_set_default_size(GTK_WINDOW(window), 540, 760);
            gtk_window_set_type_hint(GTK_WINDOW(window), GDK_WINDOW_TYPE_HINT_DIALOG);
            if (GtkWidget* parent = main_window())
                gtk_window_set_transient_for(GTK_WINDOW(window), GTK_WINDOW(parent));
            g_signal_connect(window, "delete-event", G_CALLBACK(gtk_widget_hide_on_delete), nullptr);
            // Escape and Ctrl+W close, after the focused control had its chance at the key.
            g_signal_connect_after(window,
                                   "key-press-event",
                                   G_CALLBACK(+[](GtkWidget* widget, GdkEventKey* event, gpointer) -> gboolean {
                                       const bool ctrl_w = (event->state & GDK_CONTROL_MASK) &&
                                                           gdk_keyval_to_lower(event->keyval) == GDK_KEY_w;
                                       if (event->keyval != GDK_KEY_Escape && !ctrl_w)
                                           return FALSE;
                                       gtk_widget_hide(widget);
                                       return TRUE;
                                   }),
                                   nullptr);
            g_signal_connect(window,
                             "destroy",
                             G_CALLBACK(+[](GtkWidget*, gpointer) {
                                 g_settings.window = nullptr;
                                 g_settings.muted_rows.clear();
                                 g_settings.muted_apps = nlohmann::json::array();
                                 g_settings.network_rows.clear();
                                 g_settings.networks = nlohmann::json::array();
                             }),
                             nullptr);

            GtkWidget* scroll = gtk_scrolled_window_new(nullptr, nullptr);
            gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
            GtkWidget* layout = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_container_add(GTK_CONTAINER(window), layout);
            gtk_box_pack_start(GTK_BOX(layout), page_header(_("Settings"), "settings"), FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(layout), scroll, TRUE, TRUE, 0);

            GtkWidget* column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
            gtk_container_set_border_width(GTK_CONTAINER(column), 28);
            gtk_container_add(GTK_CONTAINER(scroll), column);

            g_settings.lbl_bt_hint = gtk_label_new(_("No iPhone is paired over Bluetooth, so the Bluetooth "
                                                     "settings below cannot be changed yet."));
            gtk_label_set_xalign(GTK_LABEL(g_settings.lbl_bt_hint), 0.0);
            gtk_label_set_line_wrap(GTK_LABEL(g_settings.lbl_bt_hint), TRUE);
            gtk_style_context_add_class(gtk_widget_get_style_context(g_settings.lbl_bt_hint), "tether-setup");
            gtk_widget_set_no_show_all(g_settings.lbl_bt_hint, TRUE);
            gtk_box_pack_start(GTK_BOX(column), g_settings.lbl_bt_hint, FALSE, FALSE, 0);

            // General
            GtkWidget* general = add_group(column, _("General"), "");

            if (tether::flatpak_app_id().empty() && !g_getenv("APPIMAGE") && !g_getenv("APPDIR")) {
                g_settings.sw_autostart = new_switch();
                g_settings.sw_autostart_tray = new_switch();
                add_row(general, _("Start Tether at login"), "", g_settings.sw_autostart);
                g_settings.row_autostart_tray =
                    add_row(general, _("Start in the system tray at login"), "", g_settings.sw_autostart_tray);
                g_signal_connect(g_settings.sw_autostart, "notify::active", G_CALLBACK(on_autostart_toggled), nullptr);
                g_signal_connect(
                    g_settings.sw_autostart_tray, "notify::active", G_CALLBACK(on_autostart_toggled), nullptr);
            }

            g_settings.sw_tray = new_switch();
            gtk_switch_set_active(GTK_SWITCH(g_settings.sw_tray), tray_close_to_tray() ? TRUE : FALSE);
            g_signal_connect(g_settings.sw_tray, "notify::active", G_CALLBACK(on_tray_toggled), nullptr);
            add_row(general,
                    _("Keep running in the tray when the window is closed"),
                    _("Closing the window hides it instead of quitting Tether."),
                    g_settings.sw_tray);

            g_settings.cmb_tray_icon = gtk_combo_box_text_new();
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_settings.cmb_tray_icon), "symbolic", _("Symbolic"));
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_settings.cmb_tray_icon), "color", _("Color"));
            gtk_combo_box_set_active_id(GTK_COMBO_BOX(g_settings.cmb_tray_icon),
                                        prefs().value("tray_icon", std::string("symbolic")).c_str());
            g_signal_connect(g_settings.cmb_tray_icon, "changed", G_CALLBACK(on_tray_icon_changed), nullptr);
            add_row(general,
                    _("Tray icon"),
                    _("Symbolic follows the panel's color. Takes effect the next time Tether starts."),
                    g_settings.cmb_tray_icon);

            // iPhone notifications
            GtkWidget* ancs = add_group(
                column, _("iPhone notifications"), _("Alerts your iPhone forwards to this computer over Bluetooth."));

            g_settings.sw_ancs = new_switch();
            g_signal_connect(g_settings.sw_ancs, "notify::active", G_CALLBACK(on_ancs_toggled), nullptr);
            g_settings.row_ancs = add_row(ancs,
                                          _("Mirror iPhone notifications"),
                                          _("Disabled when pairing cannot support LE."),
                                          g_settings.sw_ancs);

            g_settings.sw_dismiss_clears = new_switch();
            g_signal_connect(
                g_settings.sw_dismiss_clears, "notify::active", G_CALLBACK(on_dismiss_clears_toggled), nullptr);
            g_settings.row_dismiss_clears = add_row(ancs,
                                                    _("Dismissing a popup clears it on the iPhone"),
                                                    _("Off leaves it there. Notifications can still dismiss it."),
                                                    g_settings.sw_dismiss_clears);

            g_settings.sw_content = new_switch();
            g_signal_connect(g_settings.sw_content, "notify::active", G_CALLBACK(on_content_toggled), nullptr);
            g_settings.row_content = add_row(ancs,
                                             _("Include the notification text"),
                                             _("Title and message content are shown, not just which app sent "
                                               "it."),
                                             g_settings.sw_content);

            g_settings.sw_app_icons = new_switch();
            g_signal_connect(g_settings.sw_app_icons, "notify::active", G_CALLBACK(on_app_icons_toggled), nullptr);
            g_settings.row_app_icons = add_row(ancs,
                                               _("Show real app icons"),
                                               _("Downloads each app's icon from Apple's App Store once. Only the "
                                                 "app's identifier is sent."),
                                               g_settings.sw_app_icons);

            // Desktop popups
            GtkWidget* popups =
                add_group(column, _("Desktop popups"), _("What Tether shows in your notification area."));

            g_settings.sw_popups = new_switch();
            g_signal_connect(g_settings.sw_popups, "notify::active", G_CALLBACK(on_popups_toggled), nullptr);
            add_row(popups,
                    _("Show desktop popups"),
                    _("Off silences iPhone alerts, new messages and arriving files."),
                    g_settings.sw_popups);

            g_settings.sw_previews = new_switch();
            g_signal_connect(g_settings.sw_previews, "notify::active", G_CALLBACK(on_previews_toggled), nullptr);
            g_settings.row_previews =
                add_row(popups, _("Show message previews"), _("Off shows only the sender."), g_settings.sw_previews);

            g_settings.list_popups = popups;

            // Security
            GtkWidget* security = add_group(column, _("Security"), _("What Tether does when the iPhone leaves."));

            g_settings.sw_lock_away = new_switch();
            g_signal_connect(g_settings.sw_lock_away, "notify::active", G_CALLBACK(on_lock_away_toggled), nullptr);
            add_row(security,
                    _("Lock the session when the iPhone goes out of range"),
                    _("Locks about half a minute after the link times out. Switching Bluetooth off on the "
                      "iPhone does not lock, and neither does suspending this machine."),
                    g_settings.sw_lock_away);

            g_settings.sw_clipboard_share = new_switch();
            g_signal_connect(
                g_settings.sw_clipboard_share, "notify::active", G_CALLBACK(on_clipboard_share_toggled), nullptr);
            add_row(security,
                    _("Share the clipboard automatically"),
                    _("Off sends it only from Send Clipboard or tether share."),
                    g_settings.sw_clipboard_share);

            // Networks
            g_settings.list_networks = add_group(
                column, _("Networks"), _("Where this computer can be found and reached over Wi-Fi or Ethernet."));

            g_settings.cmb_lan_scope = gtk_combo_box_text_new();
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_settings.cmb_lan_scope), "trusted", _("Trusted networks"));
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_settings.cmb_lan_scope), "all", _("Every network"));
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_settings.cmb_lan_scope), "off", _("Off, Bluetooth only"));
            g_signal_connect(g_settings.cmb_lan_scope, "changed", G_CALLBACK(on_lan_scope_changed), nullptr);
            add_row(g_settings.list_networks,
                    _("Show Tether on"),
                    _("Off closes the network port and stops clipboard, file and camera sharing. Bluetooth keeps "
                      "working."),
                    g_settings.cmb_lan_scope);

            // Messages
            GtkWidget* messages =
                add_group(column, _("Messages"), _("SMS and iMessage conversations synced over Bluetooth."));

            g_settings.cmb_retention = gtk_combo_box_text_new();
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_settings.cmb_retention), "encrypted", _("Encrypted"));
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_settings.cmb_retention), "plaintext", _("Unencrypted"));
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_settings.cmb_retention), "none", _("Do not keep"));
            g_signal_connect(g_settings.cmb_retention, "changed", G_CALLBACK(on_retention_changed), nullptr);
            g_settings.row_retention = add_row(messages,
                                               _("Keep message history"),
                                               _("Encrypted uses a key from your desktop keyring. Do not keep "
                                                 "deletes what is stored."),
                                               g_settings.cmb_retention);

            g_settings.sw_hide_unknown = new_switch();
            g_signal_connect(
                g_settings.sw_hide_unknown, "notify::active", G_CALLBACK(on_hide_unknown_toggled), nullptr);
            add_row(messages,
                    _("Hide messages from unknown senders"),
                    _("Threads from numbers not in your contacts are hidden. Codes still pop up and autofill."),
                    g_settings.sw_hide_unknown);

            g_settings.sw_mark_read = new_switch();
            g_signal_connect(g_settings.sw_mark_read, "notify::active", G_CALLBACK(on_mark_read_toggled), nullptr);
            add_row(messages,
                    _("Mark messages read on the iPhone"),
                    _("Opening a conversation here or copying a code marks it read there. "
                      "Off leaves that to the iPhone."),
                    g_settings.sw_mark_read);

            g_settings.lbl_keyring =
                gtk_label_new(_("Paused: no key from the desktop keyring. Unlock it, or choose Unencrypted."));
            gtk_label_set_xalign(GTK_LABEL(g_settings.lbl_keyring), 0.0);
            gtk_label_set_line_wrap(GTK_LABEL(g_settings.lbl_keyring), TRUE);
            gtk_style_context_add_class(gtk_widget_get_style_context(g_settings.lbl_keyring), "muted");
            gtk_widget_set_no_show_all(g_settings.lbl_keyring, TRUE);
            gtk_box_pack_start(GTK_BOX(column), g_settings.lbl_keyring, FALSE, FALSE, 0);

            // Contacts
            GtkWidget* contacts = add_group(column, _("Contacts"), "");

            g_settings.sw_last_name = new_switch();
            g_signal_connect(g_settings.sw_last_name, "notify::active", G_CALLBACK(on_last_name_toggled), nullptr);
            add_row(contacts,
                    _("Sort contacts by last name"),
                    _("Contacts with only one name, and businesses, sort by the name they have."),
                    g_settings.sw_last_name);

            // Experimental
            GtkWidget* experimental =
                add_group(column, _("Experimental"), _("Unfinished features. These can stop working at any time."));

            g_settings.sw_calls = new_switch();
            g_signal_connect(g_settings.sw_calls, "notify::active", G_CALLBACK(on_calls_toggled), nullptr);
            g_settings.row_calls = add_row(experimental,
                                           _("Call control over Bluetooth"),
                                           _("Answer and place calls from the Calls tab."),
                                           g_settings.sw_calls);

            g_settings.sw_phone_audio = new_switch();
            g_signal_connect(g_settings.sw_phone_audio, "notify::active", G_CALLBACK(on_phone_audio_toggled), nullptr);
            add_row(experimental,
                    _("Play the iPhone's audio on this computer"),
                    _("Music and sounds from the iPhone play here. Off sends them back to the iPhone. Calls are "
                      "not affected."),
                    g_settings.sw_phone_audio);

            sync_from_status();
        }

    } // namespace

    void settings_window_show() {
        if (!g_settings.window)
            build_window();
        if (g_settings.sw_autostart)
            sync_autostart_switches(read_autostart_settings());
        gtk_widget_show_all(g_settings.window);
        gtk_window_present(GTK_WINDOW(g_settings.window));
        // The window can open before any broadcast has arrived.
        daemon_send({{"command", "bt_status"}});
    }

    void settings_handle_event(const nlohmann::json& event) {
        if (event.value("command", std::string()) != "bt_status")
            return;
        g_settings.bt_status = event;
        if (g_settings.window)
            sync_from_status();
    }

} // namespace tether::ui
