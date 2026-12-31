/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "../../common/test/fake_fsio.hpp"
#include "../../common/test/host_threads.hpp"
#include "../run.hpp"
#include <gtest/gtest.h>

namespace {
using lz4::BlockWord;
using lz4::Checksum;
using lz4::Header;
using lz4::Outcome;
using lz4::Request;
using ours::Status;
using Args = std::vector<std::string_view>;
using Doing = Outcome::Failure::Doing;

constexpr auto KIB = usize{1} << 10;

/// "abc" ten times, and the frames lz4 1.10.0 makes of it.
constexpr auto ABC = std::string_view{"abcabcabcabcabcabcabcabcabcabc"};
constexpr auto FRAME_OF_ABC = std::string_view{
    "04224d18 6440a7 0d000000 3f616263030003506263616263 00000000 c1ab873d"}; // no option
constexpr auto FRAME_WITH_BLOCK_CHECKSUMS = std::string_view{
    "04224d18 7440bd 0d000000 3f616263030003506263616263 c1af29cc 00000000 c1ab873d"}; // -BX
constexpr auto FRAME_WITH_CONTENT_SIZE = std::string_view{
    "04224d18 6c40 1e00000000000000 72 0d000000 3f616263030003506263616263 00000000 c1ab873d"};
constexpr auto FRAME_WITHOUT_CHECKSUM = std::string_view{
    "04224d18 604082 0d000000 3f616263030003506263616263 00000000"}; // --no-frame-crc
constexpr auto FRAME_OF_XYZ = std::string_view{"04224d18 6440a7 03000080 78797a 00000000 d32f93f1"};
constexpr auto FRAME_OF_NOTHING = std::string_view{"04224d18 6440a7 00000000 055dcc02"};
constexpr auto FRAME_OF_A_CHAIN = std::string_view{
    "04224d18 44405e 0d000000 3f616263030003506263616263 00000000 c1ab873d"}; // -BD

/// The bytes |digits| are, blanks left out.
auto from_hex(std::string_view const digits) -> std::string {
    auto bytes = std::string{};
    auto high = -1;
    for (auto const digit: digits) {
        if (digit == ' ') {
            continue;
        }
        auto const value = digit <= '9' ? digit - '0' : digit - 'a' + 10;
        if (high < 0) {
            high = value;
        } else {
            bytes.push_back(static_cast<char>(high * 16 + value));
            high = -1;
        }
    }
    return bytes;
}

/// |size| bytes nothing compresses.
auto noise(usize const size) -> std::string {
    auto bytes = std::string(size, ' ');
    auto state = u64{0x9E3779B97F4A7C15};
    for (auto &byte: bytes) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        byte = static_cast<char>(state >> 32);
    }
    return bytes;
}

/// |size| bytes of lines that are alike and none the same.
auto lines(usize const size) -> std::string {
    auto text = std::string{};
    for (auto number = usize{0}; text.size() < size; ++number) {
        text += "line " + std::to_string(number * 7919 % 100'003) + " of a file made for a test\n";
    }
    text.resize(size);
    return text;
}

class RunTest: public ::testing::Test {
  protected:
    RunTest() {
        fake::files() = {};
        fake::threads() = {};
    }

    ~RunTest() override {
        EXPECT_TRUE(fake::files().open.empty()) << "a connection was left open";
    }

    static auto put_file(std::string const &path, std::string const &bytes) -> void {
        fake::files().nodes[path] = {.bytes = bytes};
    }

    static auto contents(std::string_view const path) -> std::string const & {
        return fake::files().nodes.find(path)->second.bytes;
    }

    /// Runs lz4 with |args|, which are right.
    static auto run(Args const &args) -> Outcome {
        auto const request = Request::parse(args).unwrap();
        if (request.packing.is_some()) {
            return lz4::compress(request, *request.packing, ours::Uandle::Invalid);
        }
        return lz4::decompress(request, ours::Uandle::Invalid);
    }

    /// The frame lz4 makes of |content| with |options|.
    static auto frame_of(std::string const &content, Args const &options) -> std::string {
        put_file("/in", content);
        auto args = options;
        args.insert(args.end(), {"/in", "/frame"});
        auto const outcome = run(args);
        EXPECT_TRUE(outcome.failure.is_none());
        EXPECT_EQ(outcome.content, content.size());
        EXPECT_EQ(outcome.compressed, contents("/frame").size());
        return contents("/frame");
    }

    /// What is in the file lz4 makes of |frame| with |options|.
    static auto content_of(std::string const &frame, Args const &options = {}) -> std::string {
        put_file("/frame", frame);
        // Longer than nothing: what was there before goes.
        put_file("/out", "something that was there");
        auto args = options;
        args.insert(args.end(), {"-d", "/frame", "/out"});
        auto const outcome = run(args);
        EXPECT_TRUE(outcome.failure.is_none()) << outcome.failure->why;
        EXPECT_EQ(outcome.content, contents("/out").size());
        EXPECT_EQ(outcome.compressed, frame.size());
        return contents("/out");
    }

    /// Why |frame| cannot be decompressed, which costs /out nothing.
    static auto wrong_with(std::string const &frame) -> std::string {
        put_file("/frame", frame);
        put_file("/out", "kept");
        auto const outcome = run({"-d", "/frame", "/out"});
        if (outcome.failure.is_none()) {
            return {};
        }
        EXPECT_EQ(outcome.failure->doing, Doing::Reading);
        return std::string{outcome.failure->why};
    }

    static auto expect_failure(Outcome const &outcome, Doing const doing, Status const status)
        -> void {
        ASSERT_TRUE(outcome.failure.is_some());
        EXPECT_EQ(outcome.failure->doing, doing);
        EXPECT_EQ(outcome.failure->why, ours::to_string(status));
    }
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(RunTest, WritesTheFramesOtherSystemsDo) {
    EXPECT_EQ(frame_of(std::string{ABC}, {"-b64K"}), from_hex(FRAME_OF_ABC));
    EXPECT_EQ(frame_of("xyz", {"-b64K"}), from_hex(FRAME_OF_XYZ));
    EXPECT_EQ(frame_of("", {"-b64K"}), from_hex(FRAME_OF_NOTHING));
}

TEST_F(RunTest, ReadsTheFramesOtherSystemsWrite) {
    for (auto const frame: {FRAME_OF_ABC, FRAME_WITH_BLOCK_CHECKSUMS, FRAME_WITH_CONTENT_SIZE,
                            FRAME_WITHOUT_CHECKSUM}) {
        EXPECT_EQ(content_of(from_hex(frame)), ABC) << frame;
    }
    EXPECT_EQ(content_of(from_hex(FRAME_OF_XYZ)), "xyz");
    EXPECT_EQ(content_of(from_hex(FRAME_OF_NOTHING)), "");
    // A block of nothing is no end.
    EXPECT_EQ(content_of(from_hex("04224d18 604082 00000080 03000080 78797a 00000000")), "xyz");
}

TEST_F(RunTest, GivesBackWhatItCompressed) {
    auto const contents =
        std::array{std::string{},  std::string{"x"}, lines(64 * KIB),           lines(64 * KIB + 1),
                   lines(300'000), noise(70'000),    std::string(200'000, '\0')};
    for (auto const *const level: {"-1", "-2", "-3", "-6", "-9", "-10", "-12"}) {
        for (auto const &content: contents) {
            auto const frame = frame_of(content, {level, "-b64K", "-j4"});
            EXPECT_TRUE(content_of(frame, {"-j3"}) == content) << level << ' ' << content.size();
        }
    }
    for (auto const *const size: {"-b64K", "-b256K", "-b1M", "-b4M"}) {
        // More than a batch.
        auto const content = lines(4096 * KIB + 100'000);
        EXPECT_TRUE(content_of(frame_of(content, {size, "-j2"}), {"-j2"}) == content) << size;
    }
}

TEST_F(RunTest, CompressesBetterAtAHigherLevel) {
    auto const content = lines(300'000);
    auto last = content.size();
    for (auto const *const level: {"-1", "-3", "-9", "-12"}) {
        auto const size = frame_of(content, {level}).size();
        EXPECT_LT(size, last) << level;
        last = size;
    }
}

TEST_F(RunTest, WritesTheSameOnAnyNumberOfThreads) {
    auto const content = lines(700'000) + noise(100'000) + lines(4096 * KIB);
    auto const frame = frame_of(content, {"-b64K"});
    for (auto const *const threads: {"-j2", "-j3", "-j16"}) {
        EXPECT_TRUE(frame_of(content, {"-b64K", threads}) == frame) << threads;
        EXPECT_TRUE(content_of(frame, {threads}) == content) << threads;
    }
}

TEST_F(RunTest, SaysHowManyThreadsThereWere) {
    put_file("/in", lines(3 * 64 * KIB));
    // Three blocks, and the checksum of the content.
    EXPECT_EQ(run({"-b64K", "-j16", "/in", "/frame"}).threads, 4U);
    EXPECT_EQ(run({"-dj16", "/frame", "/out"}).threads, 3U);
    EXPECT_EQ(run({"-b64K", "/in", "/frame"}).threads, 1U);
    EXPECT_EQ(run({"-d", "/frame", "/out"}).threads, 1U);
    fake::threads().room = 1;
    EXPECT_EQ(run({"-b64K", "-j16", "/in", "/frame"}).threads, 2U);
    EXPECT_EQ(run({"-dj16", "/frame", "/out"}).threads, 2U);
    EXPECT_TRUE(contents("/out") == contents("/in"));
}

TEST_F(RunTest, StoresWhatDoesNotGetShorter) {
    auto const content = noise(64 * KIB + 5);
    auto const frame = frame_of(content, {"-b64K", "-9"});
    EXPECT_EQ(frame.size(), Header::MIN_SIZE + BlockWord::SIZE + 64 * KIB + BlockWord::SIZE + 5 +
                                BlockWord::SIZE + 4);
    EXPECT_EQ(frame.substr(Header::MIN_SIZE, 4), from_hex("00000180"));
    EXPECT_TRUE(frame.substr(Header::MIN_SIZE + 4, 64 * KIB) == content.substr(0, 64 * KIB));
    // Its last four bytes that repeat save what it costs to say so, and no more.
    EXPECT_EQ(frame_of("abcdXabcdYefghijklmnop", {}).substr(Header::MIN_SIZE, 4),
              from_hex("16000080"));
}

TEST_F(RunTest, ReadsNoFrameThatIsCutShort) {
    for (auto const digits: {FRAME_WITH_BLOCK_CHECKSUMS, FRAME_WITH_CONTENT_SIZE, FRAME_OF_XYZ}) {
        auto const frame = from_hex(digits);
        for (auto size = usize{4}; size < frame.size(); ++size) {
            EXPECT_EQ(wrong_with(frame.substr(0, size)), "it ends before its frame does") << size;
        }
        EXPECT_EQ(wrong_with(""), "it is not an LZ4 frame");
    }
}

TEST_F(RunTest, GivesNoOtherContentWhenABitIsWrong) {
    for (auto const digits: {FRAME_OF_ABC, FRAME_WITH_BLOCK_CHECKSUMS, FRAME_WITH_CONTENT_SIZE,
                             FRAME_OF_XYZ, FRAME_OF_NOTHING}) {
        auto const right = from_hex(digits);
        auto const content = content_of(right);
        for (auto bit = usize{0}; bit < 8 * right.size(); ++bit) {
            auto wrong = right;
            wrong[bit / 8] = static_cast<char>(wrong[bit / 8] ^ 1 << bit % 8);
            // The last sequence of a block has four bits that nothing reads.
            if (wrong_with(wrong).empty()) {
                EXPECT_EQ(contents("/out"), content) << digits << " bit " << bit;
            }
        }
    }
}

TEST_F(RunTest, SaysWhatIsWrongWithAFrame) {
    constexpr auto BLOCK = "a block of its frame is damaged";
    // A checksum of the block, a block that is none, one longer than the header allows and one
    // whose content is.
    EXPECT_EQ(wrong_with(from_hex("04224d18 7440bd 0d000000 3f616263030003506263616263 c1af29cd "
                                  "00000000 c1ab873d")),
              BLOCK);
    EXPECT_EQ(wrong_with(from_hex("04224d18 604082 03000000 78797a 00000000")), BLOCK);
    EXPECT_EQ(wrong_with(from_hex("04224d18 604082 01000180") + std::string(65'537, 'x') +
                         from_hex("00000000")),
              BLOCK);
    auto const long_block = frame_of(std::string(100'000, 'x'), {"-b256K"});
    EXPECT_EQ(wrong_with(from_hex("04224d18 6440a7") + long_block.substr(Header::MIN_SIZE)), BLOCK);

    EXPECT_EQ(wrong_with(from_hex("04224d18 6440a7 03000080 78797b 00000000 d32f93f1")),
              "its content is not what its checksum says");
    auto header = from_hex("04224d18 6840 0400000000000000");
    auto const *const start = reinterpret_cast<u8 const *>(header.data());
    header.push_back(static_cast<char>(Checksum::of({start + 4, 10}) >> 8));
    EXPECT_EQ(wrong_with(header + from_hex("03000080 78797a 00000000")),
              "its content is not as long as its header says");
    EXPECT_EQ(wrong_with(from_hex(FRAME_OF_A_CHAIN)),
              "its blocks depend on each other, which this lz4 cannot read");
    EXPECT_EQ(wrong_with(from_hex(FRAME_OF_XYZ) + "x"), "it goes on after its frame");
    EXPECT_EQ(wrong_with(from_hex(FRAME_OF_XYZ) + from_hex(FRAME_OF_XYZ)),
              "it goes on after its frame");
}

TEST_F(RunTest, LeavesTheOutputAloneWhenTheInputIsWrongFromItsStart) {
    put_file("/out", "kept");
    expect_failure(run({"/none", "/out"}), Doing::Reading, Status::NotFound);
    EXPECT_EQ(contents("/out"), "kept");
    expect_failure(run({"-d", "/none", "/out"}), Doing::Reading, Status::NotFound);
    EXPECT_EQ(contents("/out"), "kept");
    for (auto const frame:
         {"some text", "04224d18 6440a8", "04224d18 604082 03000000 78797a 00000000"}) {
        EXPECT_NE(wrong_with(from_hex(frame)), "");
        EXPECT_EQ(contents("/out"), "kept") << frame;
    }
}

TEST_F(RunTest, KeepsTheBatchesBeforeAFailure) {
    auto const content = lines(5 * 1024 * KIB);
    put_file("/in", content);
    fake::files().nodes["/in"].breaks_at = 4500 * KIB;
    auto const compressed = run({"/in", "/frame"});
    expect_failure(compressed, Doing::Reading, Status::PeerClosed);
    EXPECT_EQ(compressed.content, 4096 * KIB);

    auto const frame = frame_of(content, {});
    put_file("/frame", frame.substr(0, frame.size() - 9));
    auto const outcome = run({"-dj2", "/frame", "/out"});
    EXPECT_EQ(outcome.failure->why, "it ends before its frame does");
    EXPECT_EQ(outcome.content, 4096 * KIB);
    EXPECT_TRUE(contents("/out") == content.substr(0, 4096 * KIB));
}

TEST_F(RunTest, SaysWhyItCannotWrite) {
    put_file("/in", noise(1000));
    fake::files().nodes["/frame"] = {.room = 500};
    expect_failure(run({"/in", "/frame"}), Doing::Writing, Status::NoSpace);
    fake::files().nodes["/frame"] = {.opens = Status::AccessDenied};
    expect_failure(run({"/in", "/frame"}), Doing::Writing, Status::AccessDenied);
    fake::files().nodes["/frame"] = {.closes = Status::NoSpace};
    expect_failure(run({"/in", "/frame"}), Doing::Writing, Status::NoSpace);

    fake::files().nodes["/frame"] = {};
    auto const _ = frame_of(noise(1000), {});
    fake::files().nodes["/out"] = {.room = 500};
    expect_failure(run({"-d", "/frame", "/out"}), Doing::Writing, Status::NoSpace);
    fake::files().nodes["/out"] = {.closes = Status::NoSpace};
    expect_failure(run({"-d", "/frame", "/out"}), Doing::Writing, Status::NoSpace);
    // Nothing is written there, so only the close can tell.
    put_file("/frame", from_hex(FRAME_OF_NOTHING));
    fake::files().nodes["/out"] = {.opens = Status::AccessDenied};
    expect_failure(run({"-d", "/frame", "/out"}), Doing::Writing, Status::AccessDenied);
}

TEST_F(RunTest, SaysWhyItCannotReadOn) {
    put_file("/frame", from_hex(FRAME_WITH_BLOCK_CHECKSUMS));
    for (auto at = usize{0}; at < contents("/frame").size(); ++at) {
        fake::files().nodes["/frame"].breaks_at = at;
        expect_failure(run({"-d", "/frame", "/out"}), Doing::Reading, Status::PeerClosed);
    }
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
