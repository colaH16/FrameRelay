// AC-158, AC-159: exact compression core, using synthetic in-memory frames only.
#include "../windows/compression_core.hpp"

#include <cstdio>
#include <cstdlib>
#include <type_traits>

// Unlike assert, this stays active when NDEBUG is defined.
#define CHECK(condition)                                                              \
    do {                                                                              \
        if (!(condition)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,      \
                         #condition);                                                 \
            std::exit(1);                                                             \
        }                                                                             \
    } while (false)

namespace {

std::size_t allocationCount = 0;
std::size_t allocationBytes = 0;
long long allocationsUntilFailure = -1; // Negative disables fault injection.

void* allocateCounted(std::size_t bytes) noexcept {
    if (allocationsUntilFailure == 0) return nullptr;
    if (allocationsUntilFailure > 0) --allocationsUntilFailure;
    ++allocationCount;
    allocationBytes += bytes;
    return std::malloc(bytes ? bytes : 1);
}

} // namespace

void* operator new(std::size_t bytes) {
    if (void* memory = allocateCounted(bytes)) return memory;
    throw std::bad_alloc();
}
void* operator new[](std::size_t bytes) {
    if (void* memory = allocateCounted(bytes)) return memory;
    throw std::bad_alloc();
}
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
    return allocateCounted(bytes);
}
void* operator new[](std::size_t bytes, const std::nothrow_t&) noexcept {
    return allocateCounted(bytes);
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {

using fr41::ExactCodec;
using fr41::detail::ExactDecoder;
using fr41::detail::FrameBytes;
using fr41::detail::PayloadCapacity;
using Bytes = std::vector<char>;

static_assert(FrameBytes == 6'144'000);
static_assert(std::is_same_v<decltype(&ExactCodec::process),
                             bool (ExactCodec::*)(const void*, unsigned, bool, unsigned&,
                                                  bool&)>);

void fillNoise(char* output, std::size_t bytes, std::uint64_t seed) {
    std::uint64_t state = seed * 0x9E3779B97F4A7C15ull + 1;
    for (std::size_t i = 0; i < bytes; ++i) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        output[i] = static_cast<char>(state >> 56);
    }
}

Bytes noise(std::uint64_t seed) {
    Bytes frame(FrameBytes);
    fillNoise(frame.data(), frame.size(), seed);
    return frame;
}

Bytes compress(const Bytes& input) {
    Bytes output(static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(input.size()))));
    const int bytes =
        LZ4_compress_default(input.data(), output.data(), static_cast<int>(input.size()),
                             static_cast<int>(output.size()));
    CHECK(bytes > 0);
    // An exactly sized copy lets memory checkers catch any payload over-read.
    return Bytes(output.begin(), output.begin() + bytes);
}

Bytes difference(const Bytes& a, const Bytes& b) {
    Bytes output(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) output[i] = static_cast<char>(a[i] ^ b[i]);
    return output;
}

void expect(ExactCodec& codec, const void* raw, unsigned index, bool verify, bool expectedKey,
            std::size_t expectedBytes) {
    unsigned bytes = 0;
    bool key = !expectedKey;
    CHECK(codec.process(raw, index, verify, bytes, key));
    CHECK(key == expectedKey);
    CHECK(bytes == expectedBytes);
}

void expectFailure(ExactCodec& codec, const void* raw, unsigned index, bool verify) {
    unsigned bytes = 123;
    bool key = true;
    CHECK(!codec.process(raw, index, verify, bytes, key));
    CHECK(bytes == 0);
    CHECK(!key);
}

void testXorHelpers() {
    // Every short length and misalignment, covering vector, word and byte tails.
    char raw[96], previous[96], original[96], delta[96];
    for (std::size_t offset = 0; offset < 16; ++offset) {
        for (std::size_t length = 0; length <= 70; ++length) {
            fillNoise(raw, sizeof raw, 1 + offset);
            fillNoise(previous, sizeof previous, 100 + length);
            std::memcpy(original, previous, sizeof original);
            std::memset(delta, 0x5A, sizeof delta);
            fr41::detail::xorAndStore(raw + offset, previous + 1, delta + 3, length);
            for (std::size_t i = 0; i < length; ++i) {
                CHECK(delta[3 + i] == static_cast<char>(raw[offset + i] ^ original[1 + i]));
                CHECK(previous[1 + i] == raw[offset + i]);
            }
            CHECK(delta[2] == 0x5A && delta[3 + length] == 0x5A);
            CHECK(previous[0] == original[0]);
            CHECK(previous[1 + length] == original[1 + length]);

            fr41::detail::xorInto(previous + 1, delta + 3, length);
            CHECK(std::memcmp(previous, original, sizeof original) == 0);
        }
    }
}

void testRoundTripsAndSizes() {
    const Bytes zero(FrameBytes, 0);
    const Bytes ones(FrameBytes, static_cast<char>(0xFF));
    const Bytes noisyA = noise(1);
    const Bytes noisyB = noise(2);
    Bytes edges = noisyB;
    edges.front() = static_cast<char>(edges.front() ^ 1);
    edges[FrameBytes / 2] = static_cast<char>(edges[FrameBytes / 2] ^ 0x80);
    edges.back() = static_cast<char>(edges.back() ^ 1);

    const Bytes* frames[] = {&zero, &zero, &noisyA, &noisyA, &noisyB, &edges, &ones, &zero};
    ExactCodec plain;
    ExactCodec verified;
    for (unsigned i = 0; i < sizeof frames / sizeof *frames; ++i) {
        const Bytes payload =
            compress(i == 0 ? *frames[i] : difference(*frames[i], *frames[i - 1]));
        expect(plain, frames[i]->data(), i, false, i == 0, payload.size());
        expect(verified, frames[i]->data(), i, true, i == 0, payload.size());
    }

    // Incompressible input may expand but must stay within the LZ4 bound.
    const std::size_t expanded = compress(noisyA).size();
    CHECK(expanded > FrameBytes && expanded <= PayloadCapacity);
    // Repeated noise is only cheap because it is coded as a delta.
    CHECK(compress(difference(noisyA, noisyA)).size() < FrameBytes / 100);

    // An unaligned source gives the same result.
    Bytes shifted(FrameBytes + 1);
    std::memcpy(shifted.data() + 1, noisyA.data(), FrameBytes);
    ExactCodec unaligned;
    expect(unaligned, shifted.data() + 1, 0, true, true, expanded);
    expect(unaligned, shifted.data() + 1, 1, true, false, compress(zero).size());
}

void testKeyCadenceAndDiscontinuity() {
    const Bytes frame = noise(3);
    const std::size_t keyBytes = compress(frame).size();
    const std::size_t sameBytes = compress(Bytes(FrameBytes, 0)).size();

    ExactCodec codec;
    for (unsigned i = 0; i <= 121; ++i) {
        const bool key = i % 60 == 0;
        expect(codec, frame.data(), i, true, key, key ? keyBytes : sameBytes);
    }
    expect(codec, frame.data(), 125, true, true, keyBytes); // Skipped indices.
    expect(codec, frame.data(), 126, true, false, sameBytes);
    expect(codec, frame.data(), 126, true, true, keyBytes); // Repeated index.
    expect(codec, frame.data(), 5, true, true, keyBytes);   // Backward jump.
    expect(codec, frame.data(), 6, true, false, sameBytes);

    // Verification needs its own prior frame, so enabling it late forces a key.
    expect(codec, frame.data(), 7, false, false, sameBytes);
    expect(codec, frame.data(), 8, true, true, keyBytes);
    expect(codec, frame.data(), 9, true, false, sameBytes);

    // Rejected arguments do not disturb the sequence.
    expectFailure(codec, nullptr, 10, true);
    expectFailure(codec, frame.data(), 10'800, true);
    expectFailure(codec, frame.data(), ~0u, true);
    expect(codec, frame.data(), 10, true, false, sameBytes);
    expect(codec, frame.data(), 10'798, true, true, keyBytes);
    expect(codec, frame.data(), 10'799, true, false, sameBytes);
}

void testDecoderReconstruction() {
    const Bytes first = noise(4);
    const Bytes second = noise(5);
    Bytes changed = second;
    const Bytes key = compress(first);
    const Bytes delta = compress(difference(second, first));

    ExactDecoder decoder;
    CHECK(!decoder.matches(first.data()));
    CHECK(decoder.decode(key.data(), key.size(), 0, true));
    CHECK(decoder.matches(first.data()));
    CHECK(decoder.decode(delta.data(), delta.size(), 1, false));
    CHECK(decoder.matches(second.data()));
    CHECK(!decoder.matches(nullptr));

    // A single wrong bit is detected anywhere in the frame.
    const std::size_t positions[] = {0, 1, FrameBytes / 2, FrameBytes - 2, FrameBytes - 1};
    for (const std::size_t position : positions) {
        changed[position] = static_cast<char>(changed[position] ^ 1);
        CHECK(!decoder.matches(changed.data()));
        changed[position] = static_cast<char>(changed[position] ^ 1);
    }
    CHECK(decoder.matches(changed.data()));

    // The wrong prior frame yields a mismatch, never a silent success.
    CHECK(decoder.decode(compress(second).data(), compress(second).size(), 0, true));
    CHECK(decoder.decode(delta.data(), delta.size(), 1, false));
    CHECK(!decoder.matches(second.data()));
}

void testDecoderRejectsInvalidInput() {
    const Bytes frame = noise(6);
    const Bytes key = compress(frame);
    const Bytes delta = compress(Bytes(FrameBytes, 0));
    ExactDecoder decoder;

    // Each rejection must also drop the reference until the next key frame.
    const auto rejects = [&](const void* payload, std::size_t bytes, unsigned index,
                             bool isKey) {
        CHECK(decoder.decode(key.data(), key.size(), 0, true));
        CHECK(!decoder.decode(payload, bytes, index, isKey));
        CHECK(!decoder.matches(frame.data()));
        CHECK(!decoder.decode(delta.data(), delta.size(), 1, false));
        CHECK(decoder.decode(key.data(), key.size(), 0, true));
        CHECK(decoder.decode(delta.data(), delta.size(), 1, false));
        CHECK(decoder.matches(frame.data()));
    };

    CHECK(!decoder.decode(delta.data(), delta.size(), 1, false)); // No key yet.
    rejects(delta.data(), delta.size(), 2, false);                // Missing index.
    rejects(delta.data(), delta.size(), 0, false);                // Repeated index.
    rejects(key.data(), key.size(), 10'800, true);                // Out of range.

    // A delta is not allowed where an independent key is required.
    CHECK(decoder.decode(key.data(), key.size(), 59, true));
    CHECK(!decoder.decode(delta.data(), delta.size(), 60, false));

    for (const bool isKey : {true, false}) {
        const Bytes& valid = isKey ? key : delta;
        rejects(nullptr, valid.size(), 1, isKey);
        rejects(valid.data(), 0, 1, isKey);
        rejects(valid.data(), PayloadCapacity + 1, 1, isKey); // Rejected before reading.
        rejects(valid.data(), ~std::size_t{0}, 1, isKey);

        const std::size_t lengths[] = {1, valid.size() / 2, valid.size() - 1};
        for (const std::size_t length : lengths) {
            const Bytes truncated(valid.begin(),
                                  valid.begin() + static_cast<std::ptrdiff_t>(length));
            rejects(truncated.data(), truncated.size(), 1, isKey);
        }
        Bytes trailing = valid;
        trailing.push_back(0);
        rejects(trailing.data(), trailing.size(), 1, isKey);

        // Well-formed LZ4 blocks that decode to the wrong frame length.
        const Bytes shortFrame = compress(Bytes(FrameBytes - 1, 0));
        const Bytes longFrame = compress(Bytes(FrameBytes + 1, 0));
        rejects(shortFrame.data(), shortFrame.size(), 1, isKey);
        rejects(longFrame.data(), longFrame.size(), 1, isKey);
    }
}

void testAllocations() {
    const Bytes frame = noise(7);
    const std::size_t keyBytes = compress(frame).size();
    const std::size_t sameBytes = compress(Bytes(FrameBytes, 0)).size();

    std::size_t startCount = allocationCount;
    const std::size_t startBytes = allocationBytes;
    ExactCodec codec;
    expectFailure(codec, nullptr, 0, true);
    CHECK(allocationCount == startCount); // Nothing is allocated before real use.

    expect(codec, frame.data(), 0, false, true, keyBytes);
    CHECK(allocationCount > startCount);
    expect(codec, frame.data(), 1, true, true, keyBytes);
    CHECK(allocationBytes - startBytes + sizeof codec <= 48u * 1024u * 1024u);

    startCount = allocationCount;
    for (unsigned i = 2; i <= 61; ++i)
        expect(codec, frame.data(), i, true, i == 60, i == 60 ? keyBytes : sameBytes);
    CHECK(allocationCount == startCount); // Steady state reuses every buffer.

    // Fail each lazy allocation in turn, then recover on the same instance.
    for (long long successes = 0; successes < 5; ++successes) {
        ExactCodec limited;
        allocationsUntilFailure = successes;
        expectFailure(limited, frame.data(), 0, true);
        allocationsUntilFailure = -1;
        expect(limited, frame.data(), 1, true, true, keyBytes);
        expect(limited, frame.data(), 2, true, false, sameBytes);
    }

    // Losing memory when verification starts must not leave a stale reference.
    ExactCodec late;
    expect(late, frame.data(), 0, false, true, keyBytes);
    allocationsUntilFailure = 0;
    expectFailure(late, frame.data(), 1, true);
    allocationsUntilFailure = -1;
    expect(late, frame.data(), 2, false, true, keyBytes);
}

} // namespace

int main() {
    testXorHelpers();
    testRoundTripsAndSizes();
    testKeyCadenceAndDiscontinuity();
    testDecoderReconstruction();
    testDecoderRejectsInvalidInput();
    testAllocations();
    std::puts("compression core tests passed");
    return 0;
}
