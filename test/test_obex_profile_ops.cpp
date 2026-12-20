#include "../src/core/src/bluetooth/profile_ops.hpp"
#include "scoped_env.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <gio/gio.h>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using tether::bluetooth::ObexProfileOps;

namespace {

    constexpr int TIMEOUT_MS = 300;

    GDBusConnection* connect_to_bus() {
        gchar* address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
        GDBusConnection* conn = g_dbus_connection_new_for_address_sync(
            address,
            static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                              G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
            nullptr,
            nullptr,
            nullptr);
        g_free(address);
        return conn;
    }

    enum class Reply { Session, Error, Never };

    // Stands in for org.bluez.obex on a private bus, recording who calls it.
    class FakeObexd {
    public:
        std::atomic<Reply> map{Reply::Session};
        std::atomic<Reply> pbap{Reply::Session};

        FakeObexd() {
            std::promise<void> ready;
            auto started = ready.get_future();
            thread_ = std::thread([this, &ready] { serve(ready); });
            started.wait();
        }

        ~FakeObexd() {
            g_main_loop_quit(loop_);
            thread_.join();
            g_main_loop_unref(loop_);
        }

        std::vector<std::string> creators(const std::string& target) {
            std::lock_guard<std::mutex> lock(mutex_);
            std::vector<std::string> out;
            for (const auto& [who, what] : created_)
                if (what == target)
                    out.push_back(who);
            return out;
        }

        std::vector<std::string> removers() {
            std::lock_guard<std::mutex> lock(mutex_);
            return removed_;
        }

    private:
        static void on_call(GDBusConnection*,
                            const gchar* sender,
                            const gchar*,
                            const gchar*,
                            const gchar* method,
                            GVariant* args,
                            GDBusMethodInvocation* invocation,
                            gpointer self) {
            static_cast<FakeObexd*>(self)->handle(sender, method, args, invocation);
        }

        void handle(const std::string& sender, const std::string& method, GVariant* args, GDBusMethodInvocation* call) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (method == "RemoveSession") {
                removed_.push_back(sender);
                g_dbus_method_invocation_return_value(call, nullptr);
                return;
            }
            GVariant* options = g_variant_get_child_value(args, 1);
            const gchar* target = "";
            g_variant_lookup(options, "Target", "&s", &target);
            created_.emplace_back(sender, target);
            const Reply reply = std::string(target) == "map" ? map : pbap;
            g_variant_unref(options);

            if (reply == Reply::Never) {
                pending_.push_back(call);
            } else if (reply == Reply::Error) {
                g_dbus_method_invocation_return_dbus_error(call, "org.bluez.obex.Error.Failed", "Forbidden");
            } else {
                const std::string path = "/org/bluez/obex/client/session" + std::to_string(created_.size());
                g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
            }
        }

        void serve(std::promise<void>& ready) {
            GMainContext* context = g_main_context_new();
            g_main_context_push_thread_default(context);
            loop_ = g_main_loop_new(context, FALSE);
            GDBusConnection* conn = connect_to_bus();
            GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(
                "<node><interface name='org.bluez.obex.Client1'>"
                "<method name='CreateSession'><arg type='s' direction='in'/>"
                "<arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
                "<method name='RemoveSession'><arg type='o' direction='in'/></method>"
                "</interface></node>",
                nullptr);
            static const GDBusInterfaceVTable vtable = {on_call, nullptr, nullptr, {nullptr}};
            g_dbus_connection_register_object(
                conn, "/org/bluez/obex", info->interfaces[0], &vtable, this, nullptr, nullptr);
            GVariant* owned = g_dbus_connection_call_sync(conn,
                                                          "org.freedesktop.DBus",
                                                          "/org/freedesktop/DBus",
                                                          "org.freedesktop.DBus",
                                                          "RequestName",
                                                          g_variant_new("(su)", "org.bluez.obex", 0),
                                                          nullptr,
                                                          G_DBUS_CALL_FLAGS_NONE,
                                                          -1,
                                                          nullptr,
                                                          nullptr);
            if (owned)
                g_variant_unref(owned);
            ready.set_value();
            g_main_loop_run(loop_);

            for (auto* call : pending_)
                g_dbus_method_invocation_return_dbus_error(call, "org.bluez.obex.Error.Failed", "gone");
            g_dbus_connection_close_sync(conn, nullptr, nullptr);
            g_object_unref(conn);
            g_dbus_node_info_unref(info);
            g_main_context_pop_thread_default(context);
            g_main_context_unref(context);
        }

        std::mutex mutex_;
        std::vector<std::pair<std::string, std::string>> created_;
        std::vector<std::string> removed_;
        std::vector<GDBusMethodInvocation*> pending_;
        GMainLoop* loop_ = nullptr;
        std::thread thread_;
    };

    class ObexProfileOpsTest : public ::testing::Test {
    protected:
        void SetUp() override {
            gchar* daemon = g_find_program_in_path("dbus-daemon");
            if (!daemon)
                GTEST_SKIP() << "dbus-daemon is not installed";
            g_free(daemon);
            bus_ = g_test_dbus_new(G_TEST_DBUS_NONE);
            g_test_dbus_up(bus_);
            obexd_ = std::make_unique<FakeObexd>();
        }

        void TearDown() override {
            obexd_.reset();
            if (bus_) {
                g_test_dbus_stop(bus_);
                g_object_unref(bus_);
            }
        }

        // Whether a caller is still on the bus, allowing the daemon a moment to notice it leave.
        static bool left_the_bus(const std::string& name) {
            GDBusConnection* conn = connect_to_bus();
            bool present = true;
            for (int i = 0; i < 100 && present; ++i) {
                GVariant* reply = g_dbus_connection_call_sync(conn,
                                                              "org.freedesktop.DBus",
                                                              "/org/freedesktop/DBus",
                                                              "org.freedesktop.DBus",
                                                              "NameHasOwner",
                                                              g_variant_new("(s)", name.c_str()),
                                                              nullptr,
                                                              G_DBUS_CALL_FLAGS_NONE,
                                                              -1,
                                                              nullptr,
                                                              nullptr);
                gboolean owned = TRUE;
                g_variant_get(reply, "(b)", &owned);
                g_variant_unref(reply);
                present = owned;
                if (present)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            g_object_unref(conn);
            return !present;
        }

        const char* previous_ = g_getenv("DBUS_SESSION_BUS_ADDRESS");
        tether::testing::ScopedEnv restore_{"DBUS_SESSION_BUS_ADDRESS", std::string(previous_ ? previous_ : "")};
        GTestDBus* bus_ = nullptr;
        std::unique_ptr<FakeObexd> obexd_;
    };

} // namespace

// obexd frees an unanswered attempt only when its caller leaves the bus.
TEST_F(ObexProfileOpsTest, AnUnansweredAttemptLeavesTheBus) {
    ObexProfileOps ops("00:11:22:33:44:55", TIMEOUT_MS);
    std::string err;
    obexd_->map = Reply::Never;
    EXPECT_TRUE(ops.create_session("map", err).empty());
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(ops.bus("map"), nullptr);

    obexd_->map = Reply::Session;
    EXPECT_FALSE(ops.create_session("map", err).empty());

    const auto callers = obexd_->creators("map");
    ASSERT_EQ(callers.size(), 2u);
    EXPECT_NE(callers[0], callers[1]);
    EXPECT_TRUE(left_the_bus(callers[0]));
}

TEST_F(ObexProfileOpsTest, ARefusedAttemptKeepsItsMessageAndLeavesTheBus) {
    ObexProfileOps ops("00:11:22:33:44:55", TIMEOUT_MS);
    std::string err;
    obexd_->map = Reply::Error;
    EXPECT_TRUE(ops.create_session("map", err).empty());
    EXPECT_EQ(tether::bluetooth::classify_obex_error(err), tether::bluetooth::ObexError::Forbidden);
    ASSERT_EQ(obexd_->creators("map").size(), 1u);
    EXPECT_TRUE(left_the_bus(obexd_->creators("map")[0]));
}

TEST_F(ObexProfileOpsTest, AFailedProfileLeavesTheOtherOpen) {
    ObexProfileOps ops("00:11:22:33:44:55", TIMEOUT_MS);
    std::string err;
    ASSERT_FALSE(ops.create_session("map", err).empty());
    GDBusConnection* map = ops.bus("map");

    obexd_->pbap = Reply::Never;
    EXPECT_TRUE(ops.create_session("pbap", err).empty());
    EXPECT_EQ(ops.bus("map"), map);
    EXPECT_FALSE(g_dbus_connection_is_closed(map));
}

TEST_F(ObexProfileOpsTest, SessionsAreRemovedByTheirOwner) {
    ObexProfileOps ops("00:11:22:33:44:55", TIMEOUT_MS);
    std::string err;
    const std::string map = ops.create_session("map", err);
    const std::string pbap = ops.create_session("pbap", err);
    ops.remove_session("pbap", pbap);
    ops.remove_session("map", map);

    const std::vector<std::string> owners = {obexd_->creators("pbap").at(0), obexd_->creators("map").at(0)};
    EXPECT_NE(owners[0], owners[1]);
    EXPECT_EQ(obexd_->removers(), owners);
}
