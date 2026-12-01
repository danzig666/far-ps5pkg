// Hashes and ciphers needed for PKG/PFS (Windows CNG + a small Keccak).
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "source.h"

namespace ps5 {

Bytes sha256(const void* p, size_t n);
inline Bytes sha256(const Bytes& b) { return sha256(b.data(), b.size()); }
Bytes hmac_sha256(const Bytes& key, const void* p, size_t n);
inline Bytes hmac_sha256(const Bytes& key, const Bytes& d) { return hmac_sha256(key, d.data(), d.size()); }
Bytes sha3_256(const void* p, size_t n);

// AES-128 in ECB mode over whole 16-byte blocks (in place).
class Aes128 {
 public:
  explicit Aes128(const u8 key[16]);
  ~Aes128();
  Aes128(const Aes128&) = delete;
  Aes128& operator=(const Aes128&) = delete;
  void encrypt(u8* p, size_t n);
  void decrypt(u8* p, size_t n);
  void cbc_decrypt(u8* p, size_t n, const u8 iv[16]);
 private:
  void* key_ = nullptr;
};

// RSA-2048 raw private decryption with PKCS#1 v1.5 unpadding.
// All values big-endian. Returns empty on failure.
Bytes rsa_decrypt_pkcs1(const Bytes& cipher, const Bytes& modulus, const Bytes& pub_exp,
                        const Bytes& p, const Bytes& q);

// AES-128-XTS over sectors; sectors below start_sector are plaintext.
class XtsSource : public Source {
 public:
  XtsSource(SourcePtr base, const u8 data_key[16], const u8 tweak_key[16], u32 sector_size,
            u64 start_sector);
  u64 size() const override { return base_->size(); }
  void read(u64 off, void* buf, size_t n) override;
 private:
  void decrypt_sector(u8* p, u64 sector);
  SourcePtr base_;
  Aes128 data_, tweak_;
  u32 sector_size_;
  u64 start_sector_;
  std::mutex mu_;
  u64 cached_sector_ = ~0ULL;
  Bytes cache_;
};

}  // namespace ps5
