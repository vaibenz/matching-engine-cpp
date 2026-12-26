// The benchmark's order flow. bench and pipeline replay the same command
// stream as the Java engine's benchmark because JavaRandom is a bit for bit
// port of java.util.Random; that is what the readme's matching trade count
// for seed 42 rests on, and nothing else checks it.
#include <cstdint>
#include <string>
#include <vector>

#include "../bench/flow.hpp"
#include "../bench/java_random.hpp"
#include "check.hpp"

using me::bench::JavaRandom;

// What java.util.Random returns for the same seeds and calls, printed by a JVM:
//   Random r = new Random(seed);
//   call i is r.nextBoolean() when i % 7 == 6, else r.nextInt(kBounds[i % 10])
// The bounds cover a power of two (one multiply and shift, no modulo), small
// bounds, 1, and bounds near 2^31 where the rejection loop draws again for a
// quarter to a half of all values (2^30 + 1 and 3 x 2^29). A port that never
// rejects, or that takes a power of two by modulo, agrees with Java only some
// of the time, and a single disagreement changes the whole stream after it.
TEST(java_random_matches_java_util_random) {
    constexpr std::int32_t kBounds[10] = {100, 16, 3, 1, 1073741825, 1610612736, 2147483647, 1 << 30, 21, 5};
    struct Case {
        std::int64_t seed;
        std::int32_t want[24];
    };
    const Case cases[] = {
        {42LL, {30, 0, 0, 0, 662969970, 595021505, 1, 714627759, 17, 2, 2, 5, 0, 0, 995688456, 326327863, 937357226,
                472231456, 14, 1, 0, 12, 1, 0}},
        {0LL, {60, 13, 1, 0, 663681053, 1182054491, 0, 641609359, 2, 2, 77, 6, 1, 1, 49567875, 377907320, 590459143,
               336012444, 17, 2, 0, 11, 0, 0}},
        {-7LL, {62, 14, 1, 0, 314447087, 677675436, 0, 212737472, 10, 1, 26, 15, 0, 1, 272470848, 1218991975,
                234734917, 380950075, 3, 0, 1, 5, 0, 0}},
        {1234567890123LL, {10, 8, 0, 0, 458291080, 470392121, 1, 617158267, 13, 3, 99, 4, 0, 0, 682482054, 961824075,
                           284126033, 96721206, 5, 0, 0, 4, 2, 0}},
    };
    for (const Case& c : cases) {
        JavaRandom r(c.seed);
        for (int i = 0; i < 24; ++i) {
            const std::int32_t got = i % 7 == 6 ? (r.next_bool() ? 1 : 0) : r.next_int(kBounds[i % 10]);
            CHECK_EQ(got, c.want[i]);
        }
    }
}

// bench [commands] [seed] and pipeline [commands] [seed]. The count must be a
// positive whole number that generate() can index with Java's 32 bit nextInt:
// "18446744073709551615" was taken (generate() then threw std::length_error and
// both tools aborted with a core dump, as "-5" did before it was refused), and so
// was "100000000000", a typo with a few zeros too many (std::bad_alloc).
TEST(bench_args_refuse_a_command_count_the_generator_cannot_run) {
    auto parse = [](std::vector<std::string> args, std::size_t& n, std::int64_t& seed) {
        args.insert(args.begin(), "bench");
        std::vector<char*> argv;
        for (std::string& a : args) argv.push_back(a.data());
        return me::bench::parse_args(static_cast<int>(argv.size()), argv.data(), n, seed);
    };
    std::size_t n = 0;
    std::int64_t seed = 0;
    CHECK(parse({}, n, seed).empty());
    CHECK_EQ(n, std::size_t{2'000'000});
    CHECK_EQ(seed, std::int64_t{42});
    CHECK(parse({"2147483647", "-5"}, n, seed).empty());  // the largest count, and any 64 bit seed
    CHECK_EQ(n, std::size_t{2'147'483'647});
    CHECK_EQ(seed, std::int64_t{-5});
    for (const char* bad : {"0", "-5", "2M", "", "2147483648", "100000000000", "18446744073709551615",
                            "18446744073709551616"})
        CHECK(!parse({bad}, n, seed).empty());
    CHECK(!parse({"1000", "4x2"}, n, seed).empty());
    CHECK(!parse({"1000", "42", "7"}, n, seed).empty());
}
