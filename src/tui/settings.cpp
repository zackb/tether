#include "app.hpp"

#include <algorithm>
#include <iterator>
#include <set>
#include <tether/i18n.hpp>

namespace tether::tui {

    namespace {

        // One daemon-backed setting. Retention and networks have more than two values.
        struct Setting {
            const char* id;
            const char* group;
            const char* title;
            const char* subtitle;
            const char* command; // sent with {"enabled": bool}; networks sends {"scope"}
            const char* status_key;
            bool fallback;
        };

        const Setting SETTINGS[] = {
            {"ancs",
             N_("iPhone notifications"),
             N_("Mirror iPhone notifications"),
             N_("Disabled when pairing cannot support LE."),
             "bt_set_ancs",
             "ancs_enabled",
             true},
            {"dismiss_clears",
             N_("iPhone notifications"),
             N_("Dismissing a popup clears it on the iPhone"),
             N_("Off leaves it there. Notifications can still dismiss it."),
             "set_dismiss_clears_phone",
             "dismiss_clears_phone",
             true},
            {"content",
             N_("iPhone notifications"),
             N_("Include the notification text"),
             N_("Title and message content are shown, not just which app sent it."),
             "bt_set_ancs_content",
             "ancs_content_enabled",
             true},
            {"app_icons",
             N_("iPhone notifications"),
             N_("Show real app icons"),
             N_("Downloads each app's icon from Apple's App Store once. Only the app's identifier is sent."),
             "bt_set_app_icons",
             "app_icons_enabled",
             false},
            {"popups",
             N_("Desktop popups"),
             N_("Show desktop popups"),
             N_("Off silences iPhone alerts, new messages and arriving files."),
             "set_desktop_popups",
             "desktop_popups_enabled",
             true},
            {"previews",
             N_("Desktop popups"),
             N_("Show message previews"),
             N_("Off shows only the sender."),
             "set_popup_previews",
             "popup_previews_enabled",
             true},
            {"lock",
             N_("Security"),
             N_("Lock the session when the iPhone goes out of range"),
             N_("Locks about half a minute after the link times out. Switching Bluetooth off on the iPhone does not "
                "lock, and neither does suspending this machine."),
             "bt_set_lock_on_away",
             "lock_on_away",
             false},
            {"clipboard",
             N_("Security"),
             N_("Share the clipboard automatically"),
             N_("Off sends it only from Send Clipboard or tether share."),
             "set_clipboard_auto_share",
             "clipboard_auto_share",
             true},
            {"networks",
             N_("Networks"),
             N_("Show Tether on"),
             N_("Off closes the network port and stops clipboard, file and camera sharing. Bluetooth keeps "
                "working."),
             "set_lan_scope",
             "lan_scope",
             true},
            {"retention",
             N_("Messages"),
             N_("Keep message history"),
             N_("Encrypted uses a key from your desktop keyring. Do not keep deletes what is stored."),
             "bt_set_retention",
             "retention",
             false},
            {"unknown",
             N_("Messages"),
             N_("Hide messages from unknown senders"),
             N_("Threads from numbers not in your contacts are hidden. Codes still pop up and autofill."),
             "set_hide_unknown_senders",
             "hide_unknown_senders",
             false},
            {"mark_read",
             N_("Messages"),
             N_("Mark messages read on the iPhone"),
             N_("Opening a conversation here or copying a code marks it read there. "
                "Off leaves that to the iPhone."),
             "set_mark_read_on_phone",
             "mark_read_on_phone",
             true},
            {"lastname",
             N_("Contacts"),
             N_("Sort contacts by last name"),
             N_("Contacts with only one name, and businesses, sort by the name they have."),
             "bt_set_contacts_by_last_name",
             "contacts_by_last_name",
             false},
            {"phoneaudio",
             N_("Experimental"),
             N_("Play the iPhone's audio on this computer"),
             N_("Music and sounds from the iPhone play here. Off sends them back to the iPhone. Calls are not "
                "affected."),
             "bt_set_phone_audio",
             "phone_audio",
             false},
            {"calls",
             N_("Experimental"),
             N_("Call control over Bluetooth"),
             N_("Answer and place calls from the Calls tab."),
             "bt_set_calls",
             "calls_enabled",
             false},
        };

        struct Choice {
            const char* wire;
            const char* label;
        };
        const Choice RETENTIONS[] = {
            {"encrypted", N_("Encrypted")},
            {"plaintext", N_("Unencrypted")},
            {"none", N_("Do not keep")},
        };
        const Choice LAN_SCOPES[] = {
            {"trusted", N_("Trusted networks")},
            {"all", N_("Every network")},
            {"off", N_("Off, Bluetooth only")},
        };

        class SettingsPage : public Page {
        public:
            std::string title() const override { return _("Settings"); }

            void set_visible(bool visible) override {
                // The page can open before any broadcast has arrived.
                if (visible)
                    app::send({{"command", "bt_status"}});
            }

            std::vector<Row> list() override {
                std::vector<Row> rows;
                const char* group = nullptr;
                for (const Setting& setting : SETTINGS) {
                    if (!group || std::string(group) != setting.group) {
                        group = setting.group;
                        if (!rows.empty())
                            rows.push_back(blank_row());
                        rows.push_back(heading(_(group)));
                    }
                    Row row;
                    row.id = setting.id;
                    row.selectable = true;
                    row.tone = usable(setting) ? Tone::Normal : Tone::Muted;
                    if (std::string(setting.id) == "retention") {
                        row.text = _(setting.title);
                        row.meta = choice_label(RETENTIONS, status_.value("retention", "encrypted"));
                    } else if (std::string(setting.id) == "networks") {
                        row.text = _(setting.title);
                        row.meta = choice_label(LAN_SCOPES, status_.value("lan_scope", "trusted"));
                    } else {
                        row.text = std::string(value(setting) ? "[x] " : "[ ] ") + _(setting.title);
                    }
                    rows.push_back(row);
                }
                return rows;
            }

            void cursor_moved(const std::string& id) override { selected_ = id; }

            std::vector<Row> detail() override {
                std::vector<Row> rows;
                const bool available = status_.value("available", false);
                const bool bonded = !status_.value("device_address", std::string()).empty();
                if (!available || !bonded) {
                    rows.push_back(text_row(_("No iPhone is paired over Bluetooth, so the Bluetooth settings below "
                                              "cannot be changed yet."),
                                            Tone::Bad));
                    rows.push_back(blank_row());
                }
                const Setting* setting = find(selected_);
                if (!setting)
                    return rows;
                rows.push_back(heading(_(setting->title)));
                rows.push_back(text_row(_(setting->subtitle), Tone::Muted));
                rows.push_back(blank_row());
                if (std::string(setting->id) == "retention") {
                    const std::string current = status_.value("retention", "encrypted");
                    for (const auto& option : RETENTIONS) {
                        Row row;
                        row.text = std::string(current == option.wire ? "(•) " : "( ) ") + _(option.label);
                        row.id = option.wire;
                        row.selectable = true;
                        row.tone = usable(*setting) ? Tone::Normal : Tone::Muted;
                        if (usable(*setting))
                            row.activate = [wire = option.wire] {
                                app::send({{"command", "bt_set_retention"}, {"retention", wire}});
                            };
                        rows.push_back(row);
                    }
                    if (current == "encrypted" && !status_.value("retention_ready", true)) {
                        rows.push_back(blank_row());
                        rows.push_back(
                            text_row(_("Paused: no key from the desktop keyring. Unlock it, or choose Unencrypted."),
                                     Tone::Bad));
                    }
                }
                const std::string scope = status_.value("lan_scope", "trusted");
                if (std::string(setting->id) == "networks") {
                    for (const auto& option : LAN_SCOPES) {
                        Row row;
                        row.text = std::string(scope == option.wire ? "(•) " : "( ) ") + _(option.label);
                        row.id = option.wire;
                        row.selectable = true;
                        row.activate = [wire = option.wire] {
                            app::send({{"command", "set_lan_scope"}, {"scope", wire}});
                        };
                        rows.push_back(row);
                    }
                }
                if (std::string(setting->id) == "networks" && scope == "trusted") {
                    rows.push_back(blank_row());
                    std::set<std::string> current;
                    for (const auto& net : status_.value("lan_networks", json::array())) {
                        const std::string key = net.value("key", "");
                        const std::string name = net.value("name", key);
                        const bool trusted = net.value("trusted", false);
                        current.insert(key);
                        rows.push_back(action_row(
                            tr_format(trusted ? _("Hide on {} (connected)") : _("Trust {} (connected)"), name),
                            [key, trusted] {
                                app::send({{"command", trusted ? "untrust_network" : "trust_network"}, {"key", key}});
                            }));
                    }
                    for (const auto& net : status_.value("trusted_networks", json::array())) {
                        const std::string key = net.value("key", "");
                        if (!current.contains(key))
                            rows.push_back(action_row(tr_format(_("Forget {}"), net.value("name", key)), [key] {
                                app::send({{"command", "untrust_network"}, {"key", key}});
                            }));
                    }
                }
                if (std::string(setting->id) == "popups") {
                    const json muted = status_.value("muted_apps", json::array());
                    if (!muted.empty())
                        rows.push_back(heading(_("Muted apps")));
                    for (const auto& app : muted) {
                        const std::string app_id = app.value("app_id", "");
                        rows.push_back(action_row(tr_format(_("Unmute {}"), app.value("app_name", app_id)), [app_id] {
                            app::send({{"command", "bt_mute_app"}, {"app_id", app_id}, {"muted", false}});
                        }));
                    }
                }
                return rows;
            }

            // Enter or Space on a list row flips it; retention and networks open their choices.
            void open(const std::string& id) override {
                const Setting* setting = find(id);
                if (!setting || std::string(setting->id) == "retention" || std::string(setting->id) == "networks")
                    return;
                if (!usable(*setting)) {
                    app::status(_("No iPhone is paired over Bluetooth, so the Bluetooth settings below cannot be "
                                  "changed yet."));
                    return;
                }
                send(*setting, !value(*setting));
            }

            bool command(const std::string& name, const std::string& args) override {
                if (name != "set")
                    return false;
                // ":set popups", ":set nopopups", ":set retention=none", ":set networks=off"
                const size_t eq = args.find('=');
                const std::string key = args.substr(0, eq);
                if (eq != std::string::npos && key == "retention") {
                    app::send({{"command", "bt_set_retention"}, {"retention", args.substr(eq + 1)}});
                    return true;
                }
                if (eq != std::string::npos && key == "networks" && has_choice(LAN_SCOPES, args.substr(eq + 1))) {
                    app::send({{"command", "set_lan_scope"}, {"scope", args.substr(eq + 1)}});
                    return true;
                }
                const bool off = key.rfind("no", 0) == 0;
                const Setting* setting = find(off ? key.substr(2) : key);
                if (!setting || std::string(setting->id) == "retention" ||
                    (eq != std::string::npos && key == "networks")) {
                    std::string names;
                    for (const Setting& s : SETTINGS)
                        names += std::string(names.empty() ? "" : ", ") + s.id;
                    app::status(tr_format(_("Settings: {}"), names));
                    return true;
                }
                send(*setting, !off);
                return true;
            }

            bool handle_event(const json& event) override {
                if (event.value("command", "") == "bt_status")
                    status_ = event;
                return false;
            }

        private:
            static void send(const Setting& setting, bool on) {
                if (std::string(setting.id) == "networks")
                    app::send({{"command", setting.command}, {"scope", on ? "trusted" : "all"}});
                else
                    app::send({{"command", setting.command}, {"enabled", on}});
            }

            static const Setting* find(const std::string& id) {
                for (const Setting& setting : SETTINGS)
                    if (id == setting.id)
                        return &setting;
                return nullptr;
            }

            bool value(const Setting& setting) const {
                // The live route wins, so a change made on the iPhone shows here too.
                if (std::string(setting.id) == "phoneaudio") {
                    const std::string route = status_.value("phone_audio_route", "unavailable");
                    return route == "unavailable" ? status_.value("phone_audio", "auto") == "here" : route == "here";
                }
                return status_.value(setting.status_key, setting.fallback);
            }

            // Which rows can change depends on the bond, as in the GTK settings.
            bool usable(const Setting& setting) const {
                const bool available = status_.value("available", false);
                const bool bonded = !status_.value("device_address", std::string()).empty();
                const bool bt_on = status_.value("enabled", true);
                const std::string id = setting.id;
                if (id == "ancs" || id == "calls" || id == "phoneaudio")
                    return available && bonded && bt_on;
                if (id == "content" || id == "app_icons")
                    return available && bonded && bt_on && status_.value("ancs_enabled", true);
                // Only mirrored iPhone popups can be cleared there.
                if (id == "dismiss_clears")
                    return available && bonded && bt_on && status_.value("ancs_enabled", true) &&
                           status_.value("desktop_popups_enabled", true);
                if (id == "retention")
                    return available && bonded;
                // Popups cover Wi-Fi file transfers too, so they never depend on a bond.
                if (id == "previews")
                    return status_.value("desktop_popups_enabled", true);
                return true;
            }

            template <size_t N> static std::string choice_label(const Choice (&options)[N], const std::string& wire) {
                for (const auto& option : options)
                    if (wire == option.wire)
                        return _(option.label);
                return wire;
            }

            template <size_t N> static bool has_choice(const Choice (&options)[N], const std::string& wire) {
                return std::any_of(
                    std::begin(options), std::end(options), [&](const Choice& option) { return wire == option.wire; });
            }

            json status_ = json::object();
            std::string selected_;
        };

    } // namespace

    std::unique_ptr<Page> make_settings_page() { return std::make_unique<SettingsPage>(); }

} // namespace tether::tui
