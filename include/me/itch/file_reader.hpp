#pragma once

// Streams an ITCH day file (raw, or gzip decompressed on the fly with zlib) in
// large chunks, carrying any message split across two reads over to the next.
//
// A truncated file is an error, not a shorter day: a gzip stream that ends
// early (an interrupted download of a multi GB file), bytes after the last gzip
// member that are not another member, and bytes left over that do not form a
// whole message all throw once everything before them has been delivered, so a
// replay or backtest never reports results for half a day as if it were the
// whole of it.

#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "messages.hpp"

namespace me::itch {

namespace detail {

// A raw file is read as it is; a gzip file (one member, or several concatenated)
// is inflated. This is zlib's inflate rather than gzread because gzread stops
// without a word at bytes after a gzip member that do not start another member:
// a day whose second member was damaged in its header, or with junk appended,
// read as a shorter day and exited 0. Here anything after the last member that
// is not another member is an error, like a truncation.
class Input {
public:
    // The file is owned by f_ from the moment it opens, so it is closed on every way out of the
    // constructor: a first read that fails (a directory opens, then fread fails with EISDIR) used to
    // throw past an explicit fclose and leave the descriptor open, since no destructor runs then.
    explicit Input(const std::string& path) : path_(path), f_(std::fopen(path.c_str(), "rb")), in_(1 << 20) {
        if (!f_) throw std::runtime_error("cannot open " + path);
        refill();
        gzip_ = z_.avail_in >= 2 && in_[0] == 0x1f && in_[1] == 0x8b;
        if (gzip_ && inflateInit2(&z_, 15 + 16) != Z_OK) throw std::runtime_error("cannot start zlib for " + path);
    }
    ~Input() {
        if (gzip_) inflateEnd(&z_);
    }
    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;

    // Up to n bytes into out, 0 once there is no more. A truncated stream or bytes
    // after the last member end the data early; check_complete reports them once
    // everything before them has been handed on.
    std::size_t read(std::uint8_t* out, std::size_t n) {
        if (!gzip_) {
            const std::size_t buffered = std::min<std::size_t>(n, z_.avail_in);  // what the gzip probe read
            std::memcpy(out, z_.next_in, buffered);
            z_.next_in += buffered;
            z_.avail_in -= static_cast<uInt>(buffered);
            std::size_t got = buffered;
            if (got < n) got += std::fread(out + got, 1, n - got, f_.get());
            if (std::ferror(f_.get())) throw std::runtime_error("read error in " + path_ + ": " + std::strerror(errno));
            return got;
        }
        z_.next_out = out;
        z_.avail_out = static_cast<uInt>(std::min<std::size_t>(n, UINT32_MAX));
        while (z_.avail_out > 0 && !truncated_ && !trailing_) {
            if (z_.avail_in == 0 && refill() == 0) {
                truncated_ = in_member_;  // the input ended inside a member
                break;
            }
            if (!in_member_) {  // between members: only another gzip header may follow
                if (z_.next_in[0] != 0x1f || (z_.avail_in > 1 && z_.next_in[1] != 0x8b)) {
                    trailing_ = true;
                    break;
                }
                inflateReset(&z_);
                in_member_ = true;
            }
            const int r = inflate(&z_, Z_NO_FLUSH);
            if (r == Z_STREAM_END) in_member_ = false;
            else if (r != Z_OK && r != Z_BUF_ERROR)
                throw std::runtime_error("read error in " + path_ + (z_.msg ? std::string(": ") + z_.msg : ""));
        }
        return n - z_.avail_out;
    }

    bool truncated() const { return truncated_; }
    bool trailing() const { return trailing_; }

private:
    std::size_t refill() {
        const std::size_t got = std::fread(in_.data(), 1, in_.size(), f_.get());
        if (std::ferror(f_.get())) throw std::runtime_error("read error in " + path_ + ": " + std::strerror(errno));
        z_.next_in = in_.data();
        z_.avail_in = static_cast<uInt>(got);
        return got;
    }

    struct Close {
        void operator()(std::FILE* f) const { std::fclose(f); }
    };

    std::string path_;
    std::unique_ptr<std::FILE, Close> f_;
    std::vector<std::uint8_t> in_;
    z_stream z_{};
    bool gzip_ = false, in_member_ = true, truncated_ = false, trailing_ = false;
};

// After the last read: a stream that ended inside a gzip member, bytes after the
// last member that are not gzip, or carried over bytes that are a cut off message.
// A file with no bytes at all (a download that never started, or a gzip of
// nothing) is not a quiet day either: a real day file always has messages.
inline void check_complete(const Input& in, const std::string& path, std::size_t leftover, std::uint64_t read) {
    if (in.truncated()) throw std::runtime_error(path + ": gzip stream ends early, the file is truncated");
    if (in.trailing())
        throw std::runtime_error(path + ": bytes after the end of the gzip stream are not gzip data, the file is "
                                        "damaged or has something appended");
    if (read == 0) throw std::runtime_error(path + ": the file is empty, there is no day to replay");
    if (leftover != 0)
        throw std::runtime_error(path + ": " + std::to_string(leftover) +
                                 " trailing bytes do not form a complete message, the file is truncated");
}

}  // namespace detail

// Calls on_batch(const Message*, n) with every complete message in each chunk read.
template <class F>
inline std::uint64_t stream_batches(const std::string& path, F&& on_batch, std::uint64_t* bytes) {
    detail::Input in(path);
    std::vector<std::uint8_t> buf(16 << 20);
    std::vector<Message> batch;
    batch.reserve(1 << 20);
    std::size_t have = 0;
    std::uint64_t messages = 0, read = 0;
    for (;;) {
        const std::size_t n = in.read(buf.data() + have, buf.size() - have);
        if (n == 0) break;
        *bytes += static_cast<std::uint64_t>(n);
        read += static_cast<std::uint64_t>(n);
        have += n;
        batch.clear();
        std::size_t used = 0;
        try {
            used = Framer::each(buf.data(), have, [&](const Message& m) { batch.push_back(m); });
        } catch (...) {
            on_batch(batch.data(), batch.size());  // the messages before a corrupt one, as stream_file delivers them
            throw;
        }
        messages += batch.size();
        on_batch(batch.data(), batch.size());
        std::memmove(buf.data(), buf.data() + used, have - used);
        have -= used;
    }
    detail::check_complete(in, path, have, read);
    return messages;
}

template <class F>
inline std::uint64_t stream_file(const std::string& path, F&& on_message, std::uint64_t* bytes) {
    detail::Input in(path);
    std::vector<std::uint8_t> buf(16 << 20);
    std::size_t have = 0;
    std::uint64_t messages = 0, read = 0;
    for (;;) {
        const std::size_t n = in.read(buf.data() + have, buf.size() - have);
        if (n == 0) break;
        *bytes += static_cast<std::uint64_t>(n);
        read += static_cast<std::uint64_t>(n);
        have += n;
        std::size_t used = Framer::each(buf.data(), have, [&](const Message& m) {
            ++messages;
            on_message(m);
        });
        std::memmove(buf.data(), buf.data() + used, have - used);  // keep a partial message for the next read
        have -= used;
    }
    detail::check_complete(in, path, have, read);
    return messages;
}

}  // namespace me::itch
