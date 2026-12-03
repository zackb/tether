#include "../src/gtk/autostart.hpp"

#include <fstream>
#include <gtest/gtest.h>
#include <iterator>

namespace fs = std::filesystem;
using tether::ui::read_autostart_settings;
using tether::ui::write_autostart_settings;

namespace {

    class GtkAutostartTest : public ::testing::Test {
    protected:
        void SetUp() override {
            gchar* dir = g_dir_make_tmp("tether-autostart-XXXXXX", nullptr);
            ASSERT_NE(dir, nullptr);
            config_home = dir;
            g_free(dir);
        }

        void TearDown() override {
            std::error_code error;
            fs::remove_all(config_home, error);
        }

        fs::path config_home;
    };

} // namespace

TEST_F(GtkAutostartTest, MissingEntryMeansBothSettingsAreOff) {
    const auto settings = read_autostart_settings(config_home);
    EXPECT_FALSE(settings.enabled);
    EXPECT_FALSE(settings.start_in_tray);
    EXPECT_FALSE(fs::exists(config_home / "autostart"));
}

TEST_F(GtkAutostartTest, WritesLaunchModeAndKeepsItWhenDisabled) {
    const auto dir = config_home / "autostart";
    fs::create_directory(dir);
    const auto custom = dir / "tether-gtk-2.desktop";
    const char* custom_entry = "[Desktop Entry]\nExec=tether-gtk --tray\n";
    std::ofstream(custom) << custom_entry;

    ASSERT_TRUE(write_autostart_settings({true, false}, nullptr, config_home));
    auto settings = read_autostart_settings(config_home);
    EXPECT_TRUE(settings.enabled);
    EXPECT_FALSE(settings.start_in_tray);

    ASSERT_TRUE(write_autostart_settings({true, true}, nullptr, config_home));
    const auto entry = dir / "io.github.zackb.tether-autostart.desktop";
    std::ifstream in(entry);
    ASSERT_TRUE(in.is_open());
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_NE(text.find("Exec=tether-gtk --tray\n"), std::string::npos);
    EXPECT_NE(text.find("Hidden=false\n"), std::string::npos);

    ASSERT_TRUE(write_autostart_settings({false, true}, nullptr, config_home));
    settings = read_autostart_settings(config_home);
    EXPECT_FALSE(settings.enabled);
    EXPECT_TRUE(settings.start_in_tray);

    ASSERT_TRUE(write_autostart_settings({true, settings.start_in_tray}, nullptr, config_home));
    settings = read_autostart_settings(config_home);
    EXPECT_TRUE(settings.enabled);
    EXPECT_TRUE(settings.start_in_tray);
    std::ifstream custom_in(custom);
    const std::string custom_text{std::istreambuf_iterator<char>(custom_in), std::istreambuf_iterator<char>()};
    EXPECT_EQ(custom_text, custom_entry);
}

TEST_F(GtkAutostartTest, ReportsWriteFailure) {
    std::ofstream(config_home / "autostart") << "not a directory";
    GError* error = nullptr;
    EXPECT_FALSE(write_autostart_settings({true, true}, &error, config_home));
    EXPECT_NE(error, nullptr);
    g_clear_error(&error);
    EXPECT_FALSE(read_autostart_settings(config_home).enabled);
}
