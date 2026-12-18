// relsig.h: release signature check (v1.1.1), shared by the launchers and the signing tool (tools/dtsign.cpp).
//
// Each GitHub release carries DirtTownVR-vX.zip and DirtTownVR-vX.zip.sig. The .sig file is one line of text:
//     DTVR-SIG-1 sha256=<64 hex> sig=<128 hex>
// sig is an ECDSA P-256 signature (r || s) of the zip's SHA-256, made with the release key. The private key never leaves the
// author's PC (it is not in the repository and not on GitHub); the public key below is built into the launcher. So a GitHub account
// that is taken over cannot publish an update the launcher accepts.
#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <string>
#include <vector>
#include <cstdio>
#include "release_pubkey.h"  // kReleasePubKey: BCRYPT_ECCPUBLIC_BLOB of the release key (written by dtsign genkey)

namespace relsig {

inline std::string hex(const unsigned char *p, size_t n) {
    static const char *d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}
inline bool unhex(const std::string &s, std::vector<unsigned char> &out) {
    if (s.size() % 2) return false;
    out.clear();
    for (size_t i = 0; i < s.size(); i += 2) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            const char c = s[i + k];
            v = v * 16 + (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1000);
        }
        if (v < 0) return false;
        out.push_back((unsigned char)v);
    }
    return true;
}
// SHA-256 of a file.
inline bool sha256File(const std::wstring &path, unsigned char out[32]) {
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
              BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0;
    static unsigned char buf[1 << 16];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof buf, f)) > 0) ok = BCryptHashData(h, buf, (ULONG)n, 0) == 0;
    ok = ok && !ferror(f) && BCryptFinishHash(h, out, 32, 0) == 0;
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    fclose(f);
    return ok;
}
inline std::string field(const std::string &t, const char *key) {
    const std::string k = std::string(key) + "=";
    size_t p = t.find(k);
    if (p == std::string::npos) return "";
    p += k.size();
    size_t e = p;
    while (e < t.size() && t[e] > ' ') e++;
    return t.substr(p, e - p);
}
// Checks the zip against the .sig text with a public key blob. why gets a short reason on failure.
inline bool verifyWith(const unsigned char *pub, ULONG pubLen, const std::wstring &zip, const std::string &sigText, std::string *why) {
    auto fail = [&](const char *w) { if (why) *why = w; return false; };
    if (sigText.compare(0, 11, "DTVR-SIG-1 ") != 0) return fail("bad signature file");
    std::vector<unsigned char> want, sig;
    if (!unhex(field(sigText, "sha256"), want) || want.size() != 32) return fail("bad signature file");
    if (!unhex(field(sigText, "sig"), sig) || sig.size() != 64) return fail("bad signature file");
    unsigned char got[32];
    if (!sha256File(zip, got)) return fail("zip could not be read");
    if (memcmp(got, want.data(), 32) != 0) return fail("zip changed or damaged");
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) == 0 &&
              BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key, (PUCHAR)pub, pubLen, 0) == 0 &&
              BCryptVerifySignature(key, nullptr, got, 32, sig.data(), 64, 0) == 0;
    if (key) BCryptDestroyKey(key);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok ? true : fail("not signed with the Dirt Town VR key");
}
inline bool verify(const std::wstring &zip, const std::string &sigText, std::string *why) {
    return verifyWith(kReleasePubKey, (ULONG)sizeof kReleasePubKey, zip, sigText, why);
}

}  // namespace relsig
