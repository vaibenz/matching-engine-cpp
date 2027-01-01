// The ITCH file reader on real files: raw and gzip, messages split across the
// 16 MB read chunks, and truncated input, which must be an error rather than a
// silently shorter day.
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include "check.hpp"
#include "me/itch/file_reader.hpp"
#include "me/itch/writer.hpp"

using namespace me::itch;

namespace {

std::string temp_path(const char* name) { return std::string(P_tmpdir) + "/me_test_" + name; }

void write_raw(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!bytes.empty()) std::fwrite(bytes.data(), 1, bytes.size(), f);  // data() may be null when empty
    std::fclose(f);
}

std::vector<std::uint8_t> gzip(const std::vector<std::uint8_t>& bytes, const std::string& path) {
    gzFile g = gzopen(path.c_str(), "wb");
    if (!bytes.empty()) gzwrite(g, bytes.data(), static_cast<unsigned>(bytes.size()));
    gzclose(g);
    std::vector<std::uint8_t> out;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    for (int c; (c = std::fgetc(f)) != EOF;) out.push_back(static_cast<std::uint8_t>(c));
    std::fclose(f);
    return out;
}

// Enough adds to span more than one 16 MB read, so the chunk carry over is exercised too.
std::vector<std::uint8_t> session(std::uint64_t n) {
    Writer w;
    w.system_event(0, 'O');
    for (std::uint64_t i = 0; i < n; ++i) w.add(i + 1, 1, i + 1, 'B', 100, "X", 10'000 + static_cast<std::uint32_t>(i % 50));
    return w.buffer();
}

struct Read {
    std::uint64_t messages = 0, refs = 0, batched = 0;
    bool threw = false;
};

Read read_both_ways(const std::string& path) {
    Read r;
    std::uint64_t bytes = 0;
    try {
        r.messages = stream_file(path, [&](const Message& m) { r.refs += m.type() == 'A' ? m.add_ref() : 0; }, &bytes);
    } catch (const std::runtime_error&) {
        r.threw = true;
    }
    bool batch_threw = false;
    try {
        r.batched = stream_batches(path, [&](const Message*, std::size_t) {}, &bytes);
    } catch (const std::runtime_error&) {
        batch_threw = true;
    }
    CHECK_EQ(r.threw, batch_threw);  // both readers agree on what is a complete file
    return r;
}

}  // namespace

TEST(file_reader_reads_raw_and_gzip_across_chunks) {
    const std::uint64_t n = 500'000;  // 19 MB: more than one 16 MB read
    auto bytes = session(n);
    const std::uint64_t ref_sum = n * (n + 1) / 2;
    std::string raw = temp_path("full.itch"), gz = temp_path("full.itch.gz");
    write_raw(raw, bytes);
    gzip(bytes, gz);
    for (const std::string& path : {raw, gz}) {
        Read r = read_both_ways(path);
        CHECK(!r.threw);
        CHECK_EQ(r.messages, n + 1);
        CHECK_EQ(r.batched, n + 1);
        CHECK_EQ(r.refs, ref_sum);
    }
    std::remove(raw.c_str());
    std::remove(gz.c_str());
}

TEST(file_reader_rejects_a_truncated_gzip_stream) {
    auto bytes = session(20'000);
    std::string gz = temp_path("cut.itch.gz");
    auto compressed = gzip(bytes, gz);
    // Cut the compressed file at a few points, as an interrupted download would.
    for (std::size_t keep : {compressed.size() / 3, compressed.size() / 2, compressed.size() - 9}) {
        write_raw(gz, std::vector<std::uint8_t>(compressed.begin(), compressed.begin() + static_cast<std::ptrdiff_t>(keep)));
        CHECK(read_both_ways(gz).threw);
    }
    std::remove(gz.c_str());
}

// A gzip file whose data is damaged (here the CRC in its trailer) throws, and the
// error says what zlib found instead of only "read error", so a corrupt download
// is not mistaken for a disk problem.
TEST(file_reader_names_the_damage_in_a_corrupt_gzip_file) {
    auto bytes = session(2'000);
    std::string gz = temp_path("badcrc.itch.gz");
    auto compressed = gzip(bytes, gz);
    compressed[compressed.size() - 6] ^= 0xFF;  // the trailer is CRC-32 then length, 4 bytes each
    write_raw(gz, compressed);
    for (int batched = 0; batched < 2; ++batched) {
        std::string what;
        std::uint64_t read = 0;
        try {
            if (batched) stream_batches(gz, [](const Message*, std::size_t) {}, &read);
            else stream_file(gz, [](const Message&) {}, &read);
        } catch (const std::runtime_error& e) {
            what = e.what();
        }
        CHECK(what.find("incorrect data check") != std::string::npos);
    }
    std::remove(gz.c_str());
}

// gzip files may hold several members back to back (pigz and cat of two .gz files
// write them), and every member is read. Bytes after the last member that do not
// start another one (junk appended, or a second member whose header was damaged)
// used to be skipped by gzread without a word, so the day silently ended early.
TEST(file_reader_reads_every_gzip_member_and_rejects_what_follows_the_last) {
    const std::uint64_t n = 3'000;
    auto first = session(n), second = session(n);
    std::string a = temp_path("m1.itch.gz"), b = temp_path("m2.itch.gz"), joined = temp_path("joined.itch.gz");
    auto both = gzip(first, a);
    auto tail = gzip(second, b);
    both.insert(both.end(), tail.begin(), tail.end());
    write_raw(joined, both);
    Read r = read_both_ways(joined);
    CHECK(!r.threw);
    CHECK_EQ(r.messages, 2 * (n + 1));
    CHECK_EQ(r.batched, 2 * (n + 1));

    const std::string junk = "not gzip: the rest of the day is missing";
    for (int damaged_header = 0; damaged_header < 2; ++damaged_header) {
        auto bad = gzip(first, a);
        if (damaged_header) {
            auto broken = tail;
            broken[1] = 0x00;  // the second member's magic number is damaged
            bad.insert(bad.end(), broken.begin(), broken.end());
        } else {
            bad.insert(bad.end(), junk.begin(), junk.end());
        }
        write_raw(joined, bad);
        std::uint64_t delivered = 0, read = 0;
        std::string what;
        try {
            stream_file(joined, [&](const Message&) { ++delivered; }, &read);
        } catch (const std::runtime_error& e) {
            what = e.what();
        }
        CHECK(what.find("not gzip data") != std::string::npos);
        CHECK_EQ(delivered, n + 1);  // everything before the bad bytes was still handed on
        CHECK(read_both_ways(joined).threw);
    }
    std::remove(a.c_str());
    std::remove(b.c_str());
    std::remove(joined.c_str());
}

TEST(file_reader_rejects_a_partial_last_message) {
    auto bytes = session(1'000);
    bytes.resize(bytes.size() - 5);  // the last add is cut off
    std::string raw = temp_path("partial.itch");
    write_raw(raw, bytes);
    CHECK(read_both_ways(raw).threw);
    std::remove(raw.c_str());
}

// A zero byte file (a download that never started) used to replay as a day with no
// messages: itch_replay reported 0 messages at "inf ns per message" and exited 0.
TEST(file_reader_rejects_an_empty_file) {
    std::string raw = temp_path("empty.itch"), gz = temp_path("empty.itch.gz");
    write_raw(raw, {});
    gzip({}, gz);  // a well formed gzip stream of nothing
    for (const std::string& path : {raw, gz}) CHECK(read_both_ways(path).threw);
    std::remove(raw.c_str());
    std::remove(gz.c_str());
}

// A message whose length does not fit its type is a corrupt file and throws, but
// both readers must first hand on every message before it, as they do before a
// truncation. The batched reader used to frame a whole 16 MB chunk into a batch
// and lose it when the framer threw, so on_batch never saw the good messages
// that preceded the bad one while stream_file had delivered them all.
TEST(file_reader_delivers_the_messages_before_a_corrupt_one) {
    const std::uint64_t n = 1'000;
    auto bytes = session(n);
    for (int b : {0, 20, int{'E'}, 0, 1}) bytes.push_back(static_cast<std::uint8_t>(b));  // an E is 31 bytes, not 20
    bytes.resize(bytes.size() + 17, 0);
    for (std::uint8_t b : session(5)) bytes.push_back(b);         // more good messages after it
    std::string raw = temp_path("corrupt.itch");
    write_raw(raw, bytes);

    std::uint64_t one = 0, batched = 0, bytes_read = 0;
    bool threw = false, batch_threw = false;
    try {
        stream_file(raw, [&](const Message&) { ++one; }, &bytes_read);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    try {
        stream_batches(raw, [&](const Message*, std::size_t k) { batched += k; }, &bytes_read);
    } catch (const std::runtime_error&) {
        batch_threw = true;
    }
    CHECK(threw);
    CHECK(batch_threw);
    CHECK_EQ(one, n + 1);
    CHECK_EQ(batched, n + 1);
    std::remove(raw.c_str());
}

namespace {

// The lowest file descriptor not in use: the one the next open would get.
int next_free_fd() {
    const int fd = ::open("/dev/null", O_RDONLY);
    ::close(fd);
    return fd;
}

}  // namespace

// A path that opens but cannot be read (a directory: fopen succeeds on Linux and the
// first fread fails with EISDIR) is an error that names the reason, and the file is
// closed again. The first read happens in the reader's constructor, and when it threw
// the file was left open, since no destructor runs for a constructor that did not
// finish: every failed attempt used up a descriptor.
TEST(file_reader_reports_a_path_it_cannot_read_and_closes_it) {
    const std::string dir = std::string(P_tmpdir);
    const int free_before = next_free_fd();
    for (int batched = 0; batched < 2; ++batched) {
        std::string what;
        std::uint64_t read = 0;
        try {
            if (batched) stream_batches(dir, [](const Message*, std::size_t) {}, &read);
            else stream_file(dir, [](const Message&) {}, &read);
        } catch (const std::runtime_error& e) {
            what = e.what();
        }
        CHECK(what.find("read error in " + dir) != std::string::npos);
        CHECK_EQ(read, 0u);
        CHECK_EQ(next_free_fd(), free_before);
    }
}

namespace {

// One gzip member, stored rather than compressed (deflate level 0) so its size follows from its input,
// with an optional FEXTRA field of extra_len bytes in its header to bring it to an exact length.
std::vector<std::uint8_t> gzip_stored(const std::vector<std::uint8_t>& bytes, unsigned extra_len) {
    z_stream z{};
    if (deflateInit2(&z, 0, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) throw std::runtime_error("zlib");
    std::vector<Bytef> extra(extra_len, 'x');
    gz_header h{};
    h.extra = extra.data();
    h.extra_len = extra_len;
    h.os = 3;
    if (extra_len) deflateSetHeader(&z, &h);
    std::vector<std::uint8_t> out(deflateBound(&z, static_cast<uLong>(bytes.size())) + extra_len + 64);
    z.next_in = const_cast<Bytef*>(bytes.data());
    z.avail_in = static_cast<uInt>(bytes.size());
    z.next_out = out.data();
    z.avail_out = static_cast<uInt>(out.size());
    const int r = deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    if (r != Z_STREAM_END) throw std::runtime_error("zlib");
    return out;
}

}  // namespace

// Between gzip members the reader looks for the next member's two magic bytes, and may see only the
// first: the reader takes the file 1 MiB at a time, so a member can start on the last byte of a read.
// Then the second byte is not in the buffer yet and must not be looked at. Read, it is one byte past
// the end of the buffer, and unless it happened to be 0x8b a well formed file was refused as having
// junk after its first member. Here the second member's 0x1f is byte 1,048,575, the last of the first read.
TEST(file_reader_reads_a_gzip_member_that_starts_on_the_last_byte_of_a_read) {
    constexpr std::size_t kRead = 1 << 20;  // detail::Input's buffer
    const std::uint64_t n = 27'000, m = 500;
    const auto first = session(n), second = session(m);
    const std::size_t plain = gzip_stored(first, 0).size();
    CHECK(plain + 2 < kRead && kRead - 1 - plain - 2 <= 65535);
    auto bytes = gzip_stored(first, static_cast<unsigned>(kRead - 1 - plain - 2));  // FEXTRA costs 2 + its length
    CHECK_EQ(bytes.size(), kRead - 1);
    const auto tail = gzip_stored(second, 0);
    bytes.insert(bytes.end(), tail.begin(), tail.end());
    CHECK(bytes[kRead - 1] == 0x1f && bytes[kRead] == 0x8b);

    std::string gz = temp_path("straddle.itch.gz");
    write_raw(gz, bytes);
    Read r = read_both_ways(gz);
    CHECK(!r.threw);
    CHECK_EQ(r.messages, n + 1 + m + 1);
    CHECK_EQ(r.batched, n + 1 + m + 1);
    CHECK_EQ(r.refs, n * (n + 1) / 2 + m * (m + 1) / 2);
    std::remove(gz.c_str());
}
