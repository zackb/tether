#include "notifications_view.hpp"
#include "daemon_client.hpp"
#include "message_format.hpp"
#include "ui_util.hpp"
#include <tether/i18n.hpp>

#include <ctime>
#include <set>
#include <string>
#include <tether/app_icons.hpp>
#include <tether/bluetooth/ancs/notifications.hpp>

namespace tether::ui {

    namespace {

        struct NotificationsState {
            GtkWidget* status_label = nullptr;
            GtkWidget* list = nullptr;
            GtkWidget* stack = nullptr;
            GtkWidget* clear_all = nullptr;
            guint refresh_timer = 0;
            bool visible = false;
            bool ready = false;
            std::set<std::string> muted;
            // last bt_notifications event
            nlohmann::json last = nlohmann::json::object();
        };

        NotificationsState g_notifications;

        void request_notifications() {
            nlohmann::json j;
            j["command"] = "bt_list_notifications";
            daemon_send(j);
        }

        // Clearing many at notifications at once reports each removal separately
        void request_notifications_soon() {
            if (g_notifications.refresh_timer)
                return;
            g_notifications.refresh_timer = g_timeout_add(
                100,
                +[](gpointer) -> gboolean {
                    g_notifications.refresh_timer = 0;
                    if (g_notifications.visible)
                        request_notifications();
                    return G_SOURCE_REMOVE;
                },
                nullptr);
        }

        void update_clear_all() {
            bool dismissable = false;
            if (const auto it = g_notifications.last.find("notifications"); it != g_notifications.last.end()) {
                for (const auto& notification : *it)
                    dismissable = dismissable || notification.value("negative_action", false);
            }
            gtk_widget_set_visible(g_notifications.clear_all, dismissable);
            gtk_widget_set_sensitive(g_notifications.clear_all, g_notifications.ready);
        }

        void on_clear_all_clicked(GtkButton*, gpointer) {
            GtkWidget* dialog = gtk_message_dialog_new(GTK_WINDOW(main_window()),
                                                       GTK_DIALOG_MODAL,
                                                       GTK_MESSAGE_QUESTION,
                                                       GTK_BUTTONS_OK_CANCEL,
                                                       "%s",
                                                       _("Clear all notifications?"));
            gtk_message_dialog_format_secondary_text(
                GTK_MESSAGE_DIALOG(dialog), "%s", _("They are cleared on the iPhone too. This cannot be undone."));
            const bool confirmed = gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK;
            gtk_widget_destroy(dialog);
            if (confirmed)
                daemon_send({{"command", "bt_clear_notifications"}});
        }

        // Same per-app icon the desktop popup uses, narrowed to what this
        // theme has.
        GtkWidget* app_icon(const nlohmann::json& notification) {
            bluetooth::ancs::Notification resolved;
            resolved.app_id = notification.value("app_id", "");
            resolved.category = static_cast<bluetooth::ancs::CategoryId>(notification.value("category", 0));

            // The app's real icon, when the daemon has cached one.
            if (const auto cached = app_icons::cached_icon(resolved.app_id); !cached.empty()) {
                int size = 24;
                gtk_icon_size_lookup(GTK_ICON_SIZE_LARGE_TOOLBAR, &size, nullptr);
                // Loaded at 2x and set as a scale-2 surface for HiDPI.
                if (GdkPixbuf* pixbuf = gdk_pixbuf_new_from_file_at_size(cached.c_str(), size * 2, size * 2, nullptr)) {
                    cairo_surface_t* surface = gdk_cairo_surface_create_from_pixbuf(pixbuf, 2, nullptr);
                    GtkWidget* image = gtk_image_new_from_surface(surface);
                    cairo_surface_destroy(surface);
                    g_object_unref(pixbuf);
                    return image;
                }
            }

            GtkIconTheme* theme = gtk_icon_theme_get_default();
            for (const auto& name : bluetooth::ancs::icon_candidates(resolved)) {
                if (gtk_icon_theme_has_icon(theme, name.c_str()))
                    return gtk_image_new_from_icon_name(name.c_str(), GTK_ICON_SIZE_LARGE_TOOLBAR);
            }
            return gtk_image_new_from_icon_name("preferences-system-notifications-symbolic",
                                                GTK_ICON_SIZE_LARGE_TOOLBAR);
        }

        void on_dismiss_clicked(GtkButton* button, gpointer) {
            nlohmann::json j;
            j["command"] = "bt_notification_action";
            j["uid"] = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "uid"));
            j["action"] = "negative";
            daemon_send(j);
            gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
        }

        void on_mute_toggled(GtkToggleButton* button, gpointer) {
            const auto* app_id = static_cast<const char*>(g_object_get_data(G_OBJECT(button), "app_id"));
            const auto* app_name = static_cast<const char*>(g_object_get_data(G_OBJECT(button), "app_name"));
            daemon_send({{"command", "bt_mute_app"},
                         {"app_id", app_id},
                         {"app_name", app_name},
                         {"muted", static_cast<bool>(gtk_toggle_button_get_active(button))}});
        }

        GtkWidget* build_row(const nlohmann::json& notification) {
            const std::string app = notification.value("app_name", notification.value("app_id", ""));
            const std::string title = notification.value("title", "");
            const std::string subtitle = notification.value("subtitle", "");
            const std::string body = notification.value("body", "");
            const std::string stamp =
                format_thread_time(notification.value("timestamp", static_cast<int64_t>(0)), std::time(nullptr));

            GtkWidget* row = gtk_list_box_row_new();
            gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);

            GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
            gtk_container_set_border_width(GTK_CONTAINER(box), 10);

            GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
            gtk_box_pack_start(GTK_BOX(header), app_icon(notification), FALSE, FALSE, 0);
            GtkWidget* app_label = gtk_label_new(nullptr);
            gtk_label_set_markup(GTK_LABEL(app_label), ("<b>" + escape_markup(app) + "</b>").c_str());
            gtk_label_set_xalign(GTK_LABEL(app_label), 0.0);
            gtk_label_set_ellipsize(GTK_LABEL(app_label), PANGO_ELLIPSIZE_END);
            gtk_box_pack_start(GTK_BOX(header), app_label, TRUE, TRUE, 0);

            if (!stamp.empty()) {
                GtkWidget* time_label = gtk_label_new(stamp.c_str());
                gtk_style_context_add_class(gtk_widget_get_style_context(time_label), "muted");
                gtk_box_pack_start(GTK_BOX(header), time_label, FALSE, FALSE, 0);
            }

            const std::string app_id = notification.value("app_id", "");
            if (!app_id.empty() && app_id != bluetooth::ancs::APP_ID_MESSAGES) {
                const bool muted = g_notifications.muted.contains(app_id);
                GtkWidget* mute = gtk_toggle_button_new();
                gtk_button_set_image(
                    GTK_BUTTON(mute),
                    gtk_image_new_from_icon_name("notifications-disabled-symbolic", GTK_ICON_SIZE_BUTTON));
                gtk_button_set_relief(GTK_BUTTON(mute), GTK_RELIEF_NONE);
                // Set before the handler connects so it does not echo back to the daemon.
                gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mute), muted);
                const std::string label =
                    muted ? tether::tr_format(_("Unmute {}"), app)
                          // TRANSLATORS: Spoken name of the button that stops desktop popups from the named app.
                          : tether::tr_format(_("Mute {} popups"), app);
                gtk_widget_set_tooltip_text(mute, label.c_str());
                set_accessible_name(mute, label);
                g_object_set_data_full(G_OBJECT(mute), "app_id", g_strdup(app_id.c_str()), g_free);
                g_object_set_data_full(G_OBJECT(mute), "app_name", g_strdup(app.c_str()), g_free);
                g_signal_connect(mute, "toggled", G_CALLBACK(on_mute_toggled), nullptr);
                gtk_box_pack_start(GTK_BOX(header), mute, FALSE, FALSE, 0);
            }

            if (notification.value("negative_action", false)) {
                GtkWidget* dismiss = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_BUTTON);
                gtk_button_set_relief(GTK_BUTTON(dismiss), GTK_RELIEF_NONE);
                gtk_widget_set_tooltip_text(dismiss, _("Dismiss on the iPhone"));
                // TRANSLATORS: Spoken name of the dismiss button on a notification from the named app.
                set_accessible_name(dismiss, tether::tr_format(_("Dismiss {} notification"), app));
                g_object_set_data(
                    G_OBJECT(dismiss), "uid", GUINT_TO_POINTER(notification.value("uid", static_cast<uint32_t>(0))));
                g_signal_connect(dismiss, "clicked", G_CALLBACK(on_dismiss_clicked), nullptr);
                gtk_box_pack_start(GTK_BOX(header), dismiss, FALSE, FALSE, 0);
            }
            gtk_box_pack_start(GTK_BOX(box), header, FALSE, FALSE, 0);

            // With content mirroring off only the app is known, so the row says
            // so rather than looking broken.
            const std::string detail = !title.empty() ? title : (!body.empty() ? body : _("New notification"));
            GtkWidget* detail_label = gtk_label_new(detail.c_str());
            gtk_label_set_xalign(GTK_LABEL(detail_label), 0.0);
            gtk_label_set_line_wrap(GTK_LABEL(detail_label), TRUE);
            gtk_label_set_line_wrap_mode(GTK_LABEL(detail_label), PANGO_WRAP_WORD_CHAR);
            gtk_label_set_selectable(GTK_LABEL(detail_label), TRUE);
            gtk_box_pack_start(GTK_BOX(box), detail_label, FALSE, FALSE, 0);

            // Whatever is left over after the primary line claimed one of them.
            std::string secondary = subtitle;
            if (!body.empty() && body != detail) {
                if (!secondary.empty())
                    secondary += "\n";
                secondary += body;
            }
            if (!secondary.empty()) {
                GtkWidget* body_label = gtk_label_new(secondary.c_str());
                gtk_label_set_xalign(GTK_LABEL(body_label), 0.0);
                gtk_label_set_line_wrap(GTK_LABEL(body_label), TRUE);
                gtk_label_set_line_wrap_mode(GTK_LABEL(body_label), PANGO_WRAP_WORD_CHAR);
                gtk_label_set_selectable(GTK_LABEL(body_label), TRUE);
                gtk_style_context_add_class(gtk_widget_get_style_context(body_label), "muted");
                gtk_box_pack_start(GTK_BOX(box), body_label, FALSE, FALSE, 0);
            }

            gtk_container_add(GTK_CONTAINER(row), box);
            return row;
        }

        void show_notifications(const nlohmann::json& event) {
            g_notifications.last = event;
            clear_list_box(g_notifications.list);
            const bool empty = !event.contains("notifications") || event["notifications"].empty();
            if (!empty) {
                for (const auto& notification : event["notifications"])
                    gtk_list_box_insert(GTK_LIST_BOX(g_notifications.list), build_row(notification), -1);
            }
            update_clear_all();
            gtk_widget_show_all(g_notifications.list);
            gtk_stack_set_visible_child_name(GTK_STACK(g_notifications.stack), empty ? "status" : "list");
        }

    } // namespace

    void notifications_view_set_visible(bool visible) {
        g_notifications.visible = visible;
        if (visible)
            request_notifications();
    }

    void notifications_view_set_muted(const nlohmann::json& muted_apps) {
        std::set<std::string> muted;
        for (const auto& app : muted_apps)
            muted.insert(app.value("app_id", ""));
        if (muted == g_notifications.muted)
            return;
        g_notifications.muted = std::move(muted);
        if (g_notifications.last.contains("notifications"))
            show_notifications(nlohmann::json(g_notifications.last));
    }

    bool notifications_view_handle_event(const nlohmann::json& event) {
        const std::string command = event.value("command", "");

        if (command == "bt_notifications") {
            show_notifications(event);
            return true;
        }
        if (command == "bt_notification_action_result") {
            if (!event.value("success", false))
                set_status_main(_("The iPhone would not take the dismissal."));
            return true;
        }
        if (command == "bt_notification" || command == "bt_notification_removed") {
            request_notifications_soon();
            return true;
        }
        if (command == "bt_connection_changed") {
            g_notifications.ready = event.value("ancs_ready", false);
            update_clear_all();
            // The daemon's reason names the actual next step, including the
            // toggle to enable on the phone, so it is shown verbatim.
            const std::string reason = event.value("ancs_reason", "");
            set_text(g_notifications.status_label,
                     g_notifications.ready ? _("No notifications yet.")
                                           : (reason.empty() ? _("Notification mirroring is unavailable.") : reason));
            return false;
        }
        return false;
    }

    GtkWidget* notifications_view_new() {
        g_notifications.stack = gtk_stack_new();

        GtkWidget* status_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        gtk_widget_set_valign(status_box, GTK_ALIGN_CENTER);
        style(status_box, "tether-empty");
        gtk_widget_set_halign(status_box, GTK_ALIGN_CENTER);
        GtkWidget* icon =
            gtk_image_new_from_icon_name("preferences-system-notifications-symbolic", GTK_ICON_SIZE_DIALOG);
        gtk_box_pack_start(GTK_BOX(status_box), icon, FALSE, FALSE, 0);
        g_notifications.status_label = gtk_label_new(_("Waiting for the iPhone."));
        gtk_label_set_line_wrap(GTK_LABEL(g_notifications.status_label), TRUE);
        gtk_label_set_line_wrap_mode(GTK_LABEL(g_notifications.status_label), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_justify(GTK_LABEL(g_notifications.status_label), GTK_JUSTIFY_CENTER);
        gtk_style_context_add_class(gtk_widget_get_style_context(g_notifications.status_label), "muted");
        gtk_box_pack_start(GTK_BOX(status_box), g_notifications.status_label, FALSE, FALSE, 0);
        gtk_stack_add_named(GTK_STACK(g_notifications.stack), status_box, "status");

        GtkWidget* scroll = gtk_scrolled_window_new(nullptr, nullptr);
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        g_notifications.list = gtk_list_box_new();
        gtk_style_context_add_class(gtk_widget_get_style_context(g_notifications.list), "tether-feed");
        gtk_list_box_set_selection_mode(GTK_LIST_BOX(g_notifications.list), GTK_SELECTION_NONE);
        gtk_container_add(GTK_CONTAINER(scroll), g_notifications.list);
        gtk_stack_add_named(GTK_STACK(g_notifications.stack), scroll, "list");

        gtk_stack_set_visible_child_name(GTK_STACK(g_notifications.stack), "status");

        g_notifications.clear_all = gtk_button_new_with_label(_("Clear All"));
        gtk_widget_set_valign(g_notifications.clear_all, GTK_ALIGN_CENTER);
        // Shown by update_clear_all() once there is something to clear.
        gtk_widget_set_no_show_all(g_notifications.clear_all, TRUE);
        g_signal_connect(g_notifications.clear_all, "clicked", G_CALLBACK(on_clear_all_clicked), nullptr);

        GtkWidget* header = page_header(_("Notifications"), "notifications");
        gtk_box_pack_end(GTK_BOX(header), g_notifications.clear_all, FALSE, FALSE, 0);

        GtkWidget* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        style(page, "tether-page");
        gtk_box_pack_start(GTK_BOX(page), header, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(page), g_notifications.stack, TRUE, TRUE, 0);
        return page;
    }

} // namespace tether::ui
