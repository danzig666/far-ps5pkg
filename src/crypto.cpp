// SPDX-License-Identifier: GPL-2.0-or-later
#include "crypto.h"

#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace ps5 {

namespace {

struct Alg {
  BCRYPT_ALG_HANDLE h = nullptr;
  Alg(LPCWSTR id, ULONG flags) {
    if (BCryptOpenAlgorithmProvider(&h, id, nullptr, flags) != 0) h = nullptr;
  }
  ~Alg() { if (h) BCryptCloseAlgorithmProvider(h, 0); }
};

BCRYPT_ALG_HANDLE alg_sha256() { static Alg a(BCRYPT_SHA256_ALGORITHM, 0); return a.h; }
BCRYPT_ALG_HANDLE alg_hmac() { static Alg a(BCRYPT_SHA256_ALGORITHM, BCRYPT_ALG_HANDLE_HMAC_FLAG); return a.h; }
BCRYPT_ALG_HANDLE alg_aes() {
  static Alg a(BCRYPT_AES_ALGORITHM, 0);
  static bool init = [] {
    if (a.h)
      BCryptSetProperty(a.h, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB,
                        sizeof(BCRYPT_CHAIN_MODE_ECB), 0);
    return true;
  }();
  (void)init;
  return a.h;
}
BCRYPT_ALG_HANDLE alg_rsa() { static Alg a(BCRYPT_RSA_ALGORITHM, 0); return a.h; }

Bytes hash_with(BCRYPT_ALG_HANDLE alg, const Bytes* key, const void* p, size_t n) {
  if (!alg) throw IoError("crypto provider unavailable");
  BCRYPT_HASH_HANDLE h = nullptr;
  if (BCryptCreateHash(alg, &h, nullptr, 0, key ? (PUCHAR)key->data() : nullptr,
                       key ? (ULONG)key->size() : 0, 0) != 0)
    throw IoError("BCryptCreateHash failed");
  BCryptHashData(h, (PUCHAR)p, (ULONG)n, 0);
  Bytes out(32);
  BCryptFinishHash(h, out.data(), 32, 0);
  BCryptDestroyHash(h);
  return out;
}

// --- Keccak-f[1600] for SHA3-256 ---
const u64 kRC[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808AULL, 0x8000000080008000ULL,
    0x000000000000808BULL, 0x0000000080000001ULL, 0x8000000080008081ULL, 0x8000000000008009ULL,
    0x000000000000008AULL, 0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000AULL,
    0x000000008000808BULL, 0x800000000000008BULL, 0x8000000000008089ULL, 0x8000000000008003ULL,
    0x8000000000008002ULL, 0x8000000000000080ULL, 0x000000000000800AULL, 0x800000008000000AULL,
    0x8000000080008081ULL, 0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL};
const int kRot[25] = {0, 1, 62, 28, 27, 36, 44, 6, 55, 20, 3, 10, 43, 25, 39, 41, 45, 15, 21, 8, 18, 2, 61, 56, 14};

inline u64 rol(u64 x, int s) { return s ? (x << s) | (x >> (64 - s)) : x; }

void keccakf(u64 a[25]) {
  for (int r = 0; r < 24; r++) {
    u64 c[5], d[5], b[25];
    for (int x = 0; x < 5; x++) c[x] = a[x] ^ a[x + 5] ^ a[x + 10] ^ a[x + 15] ^ a[x + 20];
    for (int x = 0; x < 5; x++) d[x] = c[(x + 4) % 5] ^ rol(c[(x + 1) % 5], 1);
    for (int i = 0; i < 25; i++) a[i] ^= d[i % 5];
    for (int x = 0; x < 5; x++)
      for (int y = 0; y < 5; y++) b[y + 5 * ((2 * x + 3 * y) % 5)] = rol(a[x + 5 * y], kRot[x + 5 * y]);
    for (int x = 0; x < 5; x++)
      for (int y = 0; y < 5; y++)
        a[x + 5 * y] = b[x + 5 * y] ^ (~b[(x + 1) % 5 + 5 * y] & b[(x + 2) % 5 + 5 * y]);
    a[0] ^= kRC[r];
  }
}

}  // namespace

Bytes sha256(const void* p, size_t n) { return hash_with(alg_sha256(), nullptr, p, n); }

Bytes hmac_sha256(const Bytes& key, const void* p, size_t n) { return hash_with(alg_hmac(), &key, p, n); }

Bytes sha3_256(const void* p, size_t n) {
  u64 st[25] = {};
  const size_t rate = 136;
  const u8* in = (const u8*)p;
  u8 block[rate];
  while (n >= rate) {
    for (size_t i = 0; i < rate / 8; i++) st[i] ^= le64(in + 8 * i);
    keccakf(st);
    in += rate;
    n -= rate;
  }
  memset(block, 0, rate);
  memcpy(block, in, n);
  block[n] ^= 0x06;
  block[rate - 1] ^= 0x80;
  for (size_t i = 0; i < rate / 8; i++) st[i] ^= le64(block + 8 * i);
  keccakf(st);
  Bytes out(32);
  for (int i = 0; i < 4; i++) put64(out.data() + 8 * i, st[i]);
  return out;
}

Aes128::Aes128(const u8 key[16]) {
  BCRYPT_KEY_HANDLE k = nullptr;
  if (!alg_aes() || BCryptGenerateSymmetricKey(alg_aes(), &k, nullptr, 0, (PUCHAR)key, 16, 0) != 0)
    throw IoError("AES key setup failed");
  key_ = k;
}
Aes128::~Aes128() { if (key_) BCryptDestroyKey((BCRYPT_KEY_HANDLE)key_); }

void Aes128::encrypt(u8* p, size_t n) {
  ULONG got = 0;
  if (BCryptEncrypt((BCRYPT_KEY_HANDLE)key_, p, (ULONG)n, nullptr, nullptr, 0, p, (ULONG)n, &got, 0) != 0)
    throw IoError("AES encrypt failed");
}
void Aes128::decrypt(u8* p, size_t n) {
  ULONG got = 0;
  if (BCryptDecrypt((BCRYPT_KEY_HANDLE)key_, p, (ULONG)n, nullptr, nullptr, 0, p, (ULONG)n, &got, 0) != 0)
    throw IoError("AES decrypt failed");
}
void Aes128::cbc_decrypt(u8* p, size_t n, const u8 iv[16]) {
  u8 prev[16], cur[16];
  memcpy(prev, iv, 16);
  for (size_t i = 0; i + 16 <= n; i += 16) {
    memcpy(cur, p + i, 16);
    decrypt(p + i, 16);
    for (int j = 0; j < 16; j++) p[i + j] ^= prev[j];
    memcpy(prev, cur, 16);
  }
}

Bytes rsa_decrypt_pkcs1(const Bytes& cipher, const Bytes& mod, const Bytes& e, const Bytes& p,
                        const Bytes& q) {
  if (!alg_rsa()) return {};
  BCRYPT_RSAKEY_BLOB hdr{};
  hdr.Magic = BCRYPT_RSAPRIVATE_MAGIC;
  hdr.BitLength = (ULONG)mod.size() * 8;
  hdr.cbPublicExp = (ULONG)e.size();
  hdr.cbModulus = (ULONG)mod.size();
  hdr.cbPrime1 = (ULONG)p.size();
  hdr.cbPrime2 = (ULONG)q.size();
  Bytes blob(sizeof hdr);
  memcpy(blob.data(), &hdr, sizeof hdr);
  blob.insert(blob.end(), e.begin(), e.end());
  blob.insert(blob.end(), mod.begin(), mod.end());
  blob.insert(blob.end(), p.begin(), p.end());
  blob.insert(blob.end(), q.begin(), q.end());
  BCRYPT_KEY_HANDLE k = nullptr;
  if (BCryptImportKeyPair(alg_rsa(), nullptr, BCRYPT_RSAPRIVATE_BLOB, &k, blob.data(), (ULONG)blob.size(),
                          0) != 0)
    return {};
  Bytes out(mod.size());
  ULONG got = 0;
  NTSTATUS st = BCryptDecrypt(k, (PUCHAR)cipher.data(), (ULONG)cipher.size(), nullptr, nullptr, 0,
                              out.data(), (ULONG)out.size(), &got, BCRYPT_PAD_PKCS1);
  BCryptDestroyKey(k);
  if (st != 0) return {};
  out.resize(got);
  return out;
}

XtsSource::XtsSource(SourcePtr base, const u8 data_key[16], const u8 tweak_key[16], u32 sector_size,
                     u64 start_sector)
    : base_(std::move(base)), data_(data_key), tweak_(tweak_key), sector_size_(sector_size),
      start_sector_(start_sector), cache_(sector_size) {}

void XtsSource::decrypt_sector(u8* p, u64 sector) {
  u8 t[16] = {};
  put64(t, sector);
  tweak_.encrypt(t, 16);
  // Pre-xor with tweak sequence, decrypt the whole sector in one ECB call, then xor again.
  std::vector<u8> tw(sector_size_);
  for (u32 i = 0; i < sector_size_; i += 16) {
    memcpy(&tw[i], t, 16);
    // multiply tweak by alpha in GF(2^128), little-endian convention
    u8 carry = 0;
    for (int j = 0; j < 16; j++) {
      u8 nc = t[j] >> 7;
      t[j] = (u8)((t[j] << 1) | carry);
      carry = nc;
    }
    if (carry) t[0] ^= 0x87;
  }
  for (u32 i = 0; i < sector_size_; i++) p[i] ^= tw[i];
  data_.decrypt(p, sector_size_);
  for (u32 i = 0; i < sector_size_; i++) p[i] ^= tw[i];
}

void XtsSource::read(u64 off, void* buf, size_t n) {
  u8* out = (u8*)buf;
  std::lock_guard<std::mutex> lk(mu_);
  while (n) {
    u64 sec = off / sector_size_;
    u32 in = (u32)(off % sector_size_);
    size_t k = std::min<size_t>(n, sector_size_ - in);
    if (sec < start_sector_) {
      base_->read(off, out, k);
    } else if (in == 0 && k == sector_size_) {
      base_->read(off, out, k);
      decrypt_sector(out, sec);
    } else {
      if (cached_sector_ != sec) {
        base_->read(sec * sector_size_, cache_.data(), sector_size_);
        decrypt_sector(cache_.data(), sec);
        cached_sector_ = sec;
      }
      memcpy(out, cache_.data() + in, k);
    }
    out += k; off += k; n -= k;
  }
}

}  // namespace ps5
