/*
 * Reusable scalar MD5 state machine.
 *
 * Derived with attribution from OmniOperator's StreamingMd5Context; the
 * transformation lineage is the public-domain Colin Plumb implementation.
 */

#ifndef OMNI_SUBOP_KERNEL_MD5_CONTEXT_H
#define OMNI_SUBOP_KERNEL_MD5_CONTEXT_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace omni::subop::md5 {

class Md5Context final {
 public:
    static constexpr size_t kBinaryDigestSize = 16;
    static constexpr size_t kHexDigestSize = 32;

    Md5Context();

    void Reset();
    void Update(const uint8_t* data, uint64_t size);
    void FinishBinary(uint8_t digest[kBinaryDigestSize]);
    void FinishHex(char out[kHexDigestSize]);

    static void DigestToHex(
        const uint8_t digest[kBinaryDigestSize],
        char out[kHexDigestSize]);

 private:
    void Transform(const uint8_t block[64]);

    uint32_t state_[4]{};
    uint64_t totalBytes_ = 0;
    size_t bufferedBytes_ = 0;
    uint8_t buffer_[64]{};
};

inline void Md5Context::Reset() {
    state_[0] = 0x67452301U;
    state_[1] = 0xefcdab89U;
    state_[2] = 0x98badcfeU;
    state_[3] = 0x10325476U;
    totalBytes_ = 0;
    bufferedBytes_ = 0;
    std::memset(buffer_, 0, sizeof(buffer_));
}

inline void Md5Context::Update(const uint8_t* data, uint64_t size) {
    if (size == 0) {
        return;
    }

    totalBytes_ += size;
    const auto* current = data;
    if (bufferedBytes_ != 0) {
        const uint64_t available = sizeof(buffer_) - bufferedBytes_;
        const size_t bytesToCopy = static_cast<size_t>(
            std::min<uint64_t>(size, available));
        std::memcpy(buffer_ + bufferedBytes_, current, bytesToCopy);
        bufferedBytes_ += bytesToCopy;
        current += bytesToCopy;
        size -= bytesToCopy;
        if (bufferedBytes_ == sizeof(buffer_)) {
            Transform(buffer_);
            bufferedBytes_ = 0;
        }
    }

    while (size >= sizeof(buffer_)) {
        Transform(current);
        current += sizeof(buffer_);
        size -= sizeof(buffer_);
    }

    if (size != 0) {
        const size_t tail = static_cast<size_t>(size);
        std::memcpy(buffer_, current, tail);
        bufferedBytes_ = tail;
    }
}

inline void Md5Context::FinishBinary(uint8_t digest[kBinaryDigestSize]) {
    const uint64_t bitLength = totalBytes_ * 8U;
    uint8_t padding[64]{0x80U};
    const size_t paddingSize =
        bufferedBytes_ < 56 ? 56 - bufferedBytes_ : 120 - bufferedBytes_;
    Update(padding, paddingSize);

    uint8_t encodedLength[8];
    for (uint32_t i = 0; i < 8; ++i) {
        encodedLength[i] =
            static_cast<uint8_t>((bitLength >> (i * 8U)) & 0xffU);
    }
    Update(encodedLength, sizeof(encodedLength));

    for (size_t i = 0; i < kBinaryDigestSize; ++i) {
        digest[i] = static_cast<uint8_t>(
            (state_[i / 4] >> ((i % 4) * 8U)) & 0xffU);
    }
}

inline void Md5Context::FinishHex(char out[kHexDigestSize]) {
    uint8_t digest[kBinaryDigestSize];
    FinishBinary(digest);
    DigestToHex(digest, out);
}

inline void Md5Context::DigestToHex(
    const uint8_t digest[kBinaryDigestSize],
    char out[kHexDigestSize]) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < kBinaryDigestSize; ++i) {
        out[i * 2] = kHex[(digest[i] >> 4U) & 0x0fU];
        out[i * 2 + 1] = kHex[digest[i] & 0x0fU];
    }
}

} // namespace omni::subop::md5

#endif // OMNI_SUBOP_KERNEL_MD5_CONTEXT_H
