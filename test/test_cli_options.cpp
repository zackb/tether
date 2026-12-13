#include "../src/cli/options.hpp"
#include "../src/cli/verbs.hpp"

#include <gtest/gtest.h>

using namespace tether::cli;

namespace {

    // The exit code when the command line ends in the parser, or -1 when there is an action to run.
    int parse(std::vector<std::string> words, Args& args) {
        words.insert(words.begin(), "tether");
        args = {};
        return parse_args(words, args).value_or(-1);
    }

} // namespace

TEST(CliOptions, ShortAndLongSpellingsNameTheSameOption) {
    ASSERT_NE(find_option("-g"), nullptr);
    EXPECT_EQ(find_option("-g"), find_option("--get-clipboard"));
    EXPECT_NE(find_option("--pair"), find_option("--bt-pair"));
    EXPECT_NE(find_option("--explicit-pair"), find_option("--bt-pair"));
}

TEST(CliOptions, ArgumentPlaceholdersAreNotOptions) {
    EXPECT_EQ(find_option("<addr>"), nullptr);
    EXPECT_EQ(find_option("[--explicit-pair]"), nullptr);
    EXPECT_EQ(find_option(""), nullptr);
    EXPECT_EQ(find_option("-g,"), nullptr);
}

TEST(CliOptions, EveryVerbNamesAnOption) {
    for (size_t i = 0; i < kVerbCount; ++i)
        EXPECT_NE(find_option(kVerbs[i].flag), nullptr) << kVerbs[i].verb;
}

TEST(CliOptions, AValueDoesNotSwallowTheNextFlag) {
    Args args;
    EXPECT_EQ(parse({"--bt-contacts", "--host", "10.0.0.2", "--port", "99"}, args), -1);
    EXPECT_EQ(args.action, find_option("--bt-contacts"));
    EXPECT_EQ(args.value, "");
    EXPECT_EQ(args.host, "10.0.0.2");
    EXPECT_EQ(args.port, 99);
}

TEST(CliOptions, FreeTextValuesMayStartWithADash) {
    Args args;
    EXPECT_EQ(parse({"--bt-ancs-mute", "-x"}, args), -1);
    EXPECT_EQ(args.value, "-x");
    EXPECT_EQ(parse({"--bt-send", "tel:1", "-hello"}, args), -1);
    EXPECT_EQ(args.value, "tel:1");
    EXPECT_EQ(args.second_value, "-hello");
    EXPECT_EQ(parse({"-f", "a.txt", "--to", "-phone"}, args), -1);
    EXPECT_EQ(args.send_to, "-phone");
}

TEST(CliOptions, TheLastActionWinsAndKeepsAnEarlierValue) {
    Args args;
    EXPECT_EQ(parse({"--bt-messages", "tel:9", "--bt-contacts"}, args), -1);
    EXPECT_EQ(args.flag, "--bt-contacts");
    EXPECT_EQ(args.value, "tel:9");
}

TEST(CliOptions, UnknownFlagsAreIgnoredBesideAnAction) {
    Args args;
    EXPECT_EQ(parse({"--nonsense", "--status"}, args), -1);
    EXPECT_EQ(args.flag, "--status");
    EXPECT_EQ(parse({"--nonsense"}, args), 1);
    EXPECT_EQ(parse({"--explicit-pair"}, args), 1);
}

TEST(CliOptions, ABadNumberStopsTheParse) {
    Args args;
    EXPECT_EQ(parse({"--status", "--port", "12x"}, args), 1);
    EXPECT_EQ(parse({"--discover", "--timeout", "soon"}, args), 1);
}
