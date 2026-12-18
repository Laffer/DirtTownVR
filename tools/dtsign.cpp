// dtsign: makes and uses the Dirt Town VR release key (v1.1.1). Console tool, not shipped.
//
//   dtsign genkey <keyfile> <pubheader>   make a new ECDSA P-256 key; the private key goes to <keyfile>, encrypted with Windows DPAPI
//                                         for this Windows account; the public key goes to <pubheader> (src/release_pubkey.h)
//   dtsign sign <keyfile> <zip>           write <zip>.sig (see src/relsig.h), then check it with the built-in public key
//   dtsign verify <zip> [<sigfile>]       check <zip> against <zip>.sig (or <sigfile>) with the built-in public key
//
// Keep <keyfile> outside the repository and off GitHub. Lose it and the launchers out there cannot take signed updates any more.
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <cstdio>
#include <string>
#include <vector>
#include "relsig.h"

static bool readAll(const std::wstring &p, std::vector<unsigned char> &d) {
    FILE *f = _wfopen(p.c_str(), L"rb");
    if (!f) return false;
    unsigned char b[4096];
    size_t n;
    d.clear();
    while ((n = fread(b, 1, sizeof b, f)) > 0) d.insert(d.end(), b, b + n);
    fclose(f);
    return true;
}
static bool writeAll(const std::wstring &p, const void *d, size_t n) {
    FILE *f = _wfopen(p.c_str(), L"wb");
    if (!f) return false;
    const bool ok = fwrite(d, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

static int genkey(const std::wstring &keyFile, const std::wstring &header) {
    if (GetFileAttributesW(keyFile.c_str()) != INVALID_FILE_ATTRIBUTES) { fwprintf(stderr, L"%ls exists already; not replacing a release key\n", keyFile.c_str()); return 1; }
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) || BCryptGenerateKeyPair(alg, &key, 256, 0) || BCryptFinalizeKeyPair(key, 0)) { fprintf(stderr, "key generation failed\n"); return 1; }
    ULONG n = 0;
    std::vector<unsigned char> priv, pub;
    BCryptExportKey(key, nullptr, BCRYPT_ECCPRIVATE_BLOB, nullptr, 0, &n, 0);
    priv.resize(n);
    if (BCryptExportKey(key, nullptr, BCRYPT_ECCPRIVATE_BLOB, priv.data(), n, &n, 0)) return 1;
    BCryptExportKey(key, nullptr, BCRYPT_ECCPUBLIC_BLOB, nullptr, 0, &n, 0);
    pub.resize(n);
    if (BCryptExportKey(key, nullptr, BCRYPT_ECCPUBLIC_BLOB, pub.data(), n, &n, 0)) return 1;
    BCryptDestroyKey(key);
    BCryptCloseAlgorithmProvider(alg, 0);
    DATA_BLOB in{(DWORD)priv.size(), priv.data()}, out{};
    if (!CryptProtectData(&in, L"Dirt Town VR release key", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) { fprintf(stderr, "DPAPI failed (%lu)\n", GetLastError()); return 1; }
    SecureZeroMemory(priv.data(), priv.size());
    const bool ok = writeAll(keyFile, out.pbData, out.cbData);
    LocalFree(out.pbData);
    if (!ok) { fprintf(stderr, "could not write the key file\n"); return 1; }
    std::string h = "// release_pubkey.h: public half of the Dirt Town VR release key (written by tools/dtsign genkey). The launcher accepts\r\n"
                    "// an update only if its .sig was made with the matching private key, which is kept off GitHub. See src/relsig.h.\r\n"
                    "#pragma once\r\nstatic const unsigned char kReleasePubKey[] = {";
    for (size_t i = 0; i < pub.size(); i++) {
        char b[8];
        snprintf(b, sizeof b, "%s0x%02x", i ? "," : "", pub[i]);
        if (i % 16 == 0) h += "\r\n    ";
        h += b;
    }
    h += "};\r\n";
    if (!writeAll(header, h.data(), h.size())) { fprintf(stderr, "could not write the header\n"); return 1; }
    printf("release key made; public key fingerprint (sha256 of the blob) follows\n");
    BCRYPT_ALG_HANDLE ha = nullptr;
    unsigned char fp[32];
    BCryptOpenAlgorithmProvider(&ha, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    BCryptHash(ha, nullptr, 0, pub.data(), (ULONG)pub.size(), fp, 32);
    BCryptCloseAlgorithmProvider(ha, 0);
    printf("%s\n", relsig::hex(fp, 32).c_str());
    return 0;
}

static int sign(const std::wstring &keyFile, const std::wstring &zip) {
    std::vector<unsigned char> enc;
    if (!readAll(keyFile, enc)) { fwprintf(stderr, L"cannot read %ls\n", keyFile.c_str()); return 1; }
    DATA_BLOB in{(DWORD)enc.size(), enc.data()}, out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) { fprintf(stderr, "cannot decrypt the key (another Windows account?) (%lu)\n", GetLastError()); return 1; }
    unsigned char hash[32];
    if (!relsig::sha256File(zip, hash)) { fwprintf(stderr, L"cannot read %ls\n", zip.c_str()); LocalFree(out.pbData); return 1; }
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    unsigned char sig[64];
    ULONG n = 0;
    const bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) == 0 &&
                    BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPRIVATE_BLOB, &key, out.pbData, out.cbData, 0) == 0 &&
                    BCryptSignHash(key, nullptr, hash, 32, sig, 64, &n, 0) == 0 && n == 64;
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    if (key) BCryptDestroyKey(key);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) { fprintf(stderr, "signing failed\n"); return 1; }
    const std::string line = "DTVR-SIG-1 sha256=" + relsig::hex(hash, 32) + " sig=" + relsig::hex(sig, 64) + "\n";
    if (!writeAll(zip + L".sig", line.data(), line.size())) { fprintf(stderr, "cannot write the .sig\n"); return 1; }
    std::string why;
    if (!relsig::verify(zip, line, &why)) { fprintf(stderr, "signed, but the built-in public key does not accept it: %s\n", why.c_str()); return 1; }
    printf("signed and checked: %ls.sig\n", zip.c_str());
    return 0;
}

static int verify(const std::wstring &zip, const std::wstring &sigFile) {
    std::vector<unsigned char> s;
    if (!readAll(sigFile, s)) { fwprintf(stderr, L"cannot read %ls\n", sigFile.c_str()); return 2; }
    std::string why;
    if (relsig::verify(zip, std::string(s.begin(), s.end()), &why)) { printf("OK: signed with the release key\n"); return 0; }
    printf("REJECTED: %s\n", why.c_str());
    return 1;
}

int wmain(int argc, wchar_t **argv) {
    if (argc == 4 && !wcscmp(argv[1], L"genkey")) return genkey(argv[2], argv[3]);
    if (argc == 4 && !wcscmp(argv[1], L"sign")) return sign(argv[2], argv[3]);
    if ((argc == 3 || argc == 4) && !wcscmp(argv[1], L"verify")) return verify(argv[2], argc == 4 ? argv[3] : std::wstring(argv[2]) + L".sig");
    fprintf(stderr, "usage: dtsign genkey <keyfile> <pubheader> | sign <keyfile> <zip> | verify <zip> [<sigfile>]\n");
    return 2;
}
