// SPDX-License-Identifier: GPL-2.0-or-later
//
// The crypto vector: every Xc export calls through a table of functions
// that XcUpdateCrypto lets a title replace entry by entry (a NULL entry in
// the new vector keeps the current one); the ROM vector it hands back is
// this kernel's own implementations (as Cxbx-Reloaded and nboxkrnl keep it).
#include "ke.h"

extern "C" {
VOID XBOXAPI XcDefaultSHAInit(UCHAR* context);
VOID XBOXAPI XcDefaultSHAUpdate(UCHAR* context, const UCHAR* input, ULONG length);
VOID XBOXAPI XcDefaultSHAFinal(UCHAR* context, UCHAR* digest);
VOID XBOXAPI XcDefaultRC4Key(PUCHAR key_state, ULONG key_length, PUCHAR key);
VOID XBOXAPI XcDefaultRC4Crypt(PUCHAR key_state, ULONG length, PUCHAR data);
VOID XBOXAPI XcDefaultHMAC(const UCHAR* key, ULONG key_length, const UCHAR* data1, ULONG length1, const UCHAR* data2,
                           ULONG length2, UCHAR* digest);
ULONG XBOXAPI XcDefaultPKEncPublic(PUCHAR public_key, PUCHAR input, PUCHAR output);
ULONG XBOXAPI XcDefaultPKDecPrivate(PUCHAR private_key, PUCHAR input, PUCHAR output);
ULONG XBOXAPI XcDefaultPKGetKeyLen(PUCHAR public_key);
BOOLEAN XBOXAPI XcDefaultVerifyPKCS1Signature(PUCHAR signature, PUCHAR public_key, PUCHAR digest);
ULONG XBOXAPI XcDefaultModExp(PULONG result, PULONG base, PULONG exponent, PULONG modulus, ULONG modulus_length);
VOID XBOXAPI XcDefaultDESKeyParity(PUCHAR key, ULONG key_length);
VOID XBOXAPI XcDefaultKeyTable(ULONG cipher, PUCHAR key_table, PUCHAR key);
VOID XBOXAPI XcDefaultBlockCrypt(ULONG cipher, PUCHAR output, PUCHAR input, PUCHAR key_table, ULONG op);
VOID XBOXAPI XcDefaultBlockCryptCBC(ULONG cipher, ULONG input_length, PUCHAR output, PUCHAR input, PUCHAR key_table,
                                    ULONG op, PUCHAR feedback);
}

namespace {

// No crypto service is known to this kernel: the call does nothing and
// returns 0 (as Cxbx-Reloaded's; the console's behaviour is untested).
ULONG XBOXAPI default_crypt_service(ULONG, PVOID) { return 0; }

struct CryptoVector {
    VOID(XBOXAPI* SHAInit)(UCHAR*);
    VOID(XBOXAPI* SHAUpdate)(UCHAR*, const UCHAR*, ULONG);
    VOID(XBOXAPI* SHAFinal)(UCHAR*, UCHAR*);
    VOID(XBOXAPI* RC4Key)(PUCHAR, ULONG, PUCHAR);
    VOID(XBOXAPI* RC4Crypt)(PUCHAR, ULONG, PUCHAR);
    VOID(XBOXAPI* HMAC)(const UCHAR*, ULONG, const UCHAR*, ULONG, const UCHAR*, ULONG, UCHAR*);
    ULONG(XBOXAPI* PKEncPublic)(PUCHAR, PUCHAR, PUCHAR);
    ULONG(XBOXAPI* PKDecPrivate)(PUCHAR, PUCHAR, PUCHAR);
    ULONG(XBOXAPI* PKGetKeyLen)(PUCHAR);
    BOOLEAN(XBOXAPI* VerifyPKCS1Signature)(PUCHAR, PUCHAR, PUCHAR);
    ULONG(XBOXAPI* ModExp)(PULONG, PULONG, PULONG, PULONG, ULONG);
    VOID(XBOXAPI* DESKeyParity)(PUCHAR, ULONG);
    VOID(XBOXAPI* KeyTable)(ULONG, PUCHAR, PUCHAR);
    VOID(XBOXAPI* BlockCrypt)(ULONG, PUCHAR, PUCHAR, PUCHAR, ULONG);
    VOID(XBOXAPI* BlockCryptCBC)(ULONG, ULONG, PUCHAR, PUCHAR, PUCHAR, ULONG, PUCHAR);
    ULONG(XBOXAPI* CryptService)(ULONG, PVOID);
};
static_assert(sizeof(CryptoVector) == 16 * 4);

const CryptoVector g_rom = {
    XcDefaultSHAInit,     XcDefaultSHAUpdate,   XcDefaultSHAFinal,    XcDefaultRC4Key,
    XcDefaultRC4Crypt,    XcDefaultHMAC,        XcDefaultPKEncPublic, XcDefaultPKDecPrivate,
    XcDefaultPKGetKeyLen, XcDefaultVerifyPKCS1Signature, XcDefaultModExp, XcDefaultDESKeyParity,
    XcDefaultKeyTable,    XcDefaultBlockCrypt,  XcDefaultBlockCryptCBC, default_crypt_service,
};
CryptoVector g_vector = g_rom;

}  // namespace

extern "C" VOID XBOXAPI XcUpdateCrypto(const CryptoVector* new_vector, CryptoVector* rom_vector) {
    auto* from = reinterpret_cast<void* const*>(new_vector);
    auto* to = reinterpret_cast<void**>(&g_vector);
    for (ULONG i = 0; i < sizeof(CryptoVector) / sizeof(void*); ++i)
        if (from[i]) to[i] = from[i];
    if (rom_vector) *rom_vector = g_rom;
}
XK_EXPORT(XcUpdateCrypto);

extern "C" VOID XBOXAPI XcSHAInit(UCHAR* context) { g_vector.SHAInit(context); }
XK_EXPORT(XcSHAInit);
extern "C" VOID XBOXAPI XcSHAUpdate(UCHAR* context, const UCHAR* input, ULONG length) {
    g_vector.SHAUpdate(context, input, length);
}
XK_EXPORT(XcSHAUpdate);
extern "C" VOID XBOXAPI XcSHAFinal(UCHAR* context, UCHAR* digest) { g_vector.SHAFinal(context, digest); }
XK_EXPORT(XcSHAFinal);
extern "C" VOID XBOXAPI XcRC4Key(PUCHAR key_state, ULONG key_length, PUCHAR key) {
    g_vector.RC4Key(key_state, key_length, key);
}
XK_EXPORT(XcRC4Key);
extern "C" VOID XBOXAPI XcRC4Crypt(PUCHAR key_state, ULONG length, PUCHAR data) {
    g_vector.RC4Crypt(key_state, length, data);
}
XK_EXPORT(XcRC4Crypt);
extern "C" VOID XBOXAPI XcHMAC(const UCHAR* key, ULONG key_length, const UCHAR* data1, ULONG length1,
                               const UCHAR* data2, ULONG length2, UCHAR* digest) {
    // A key over 64 bytes (XcDefaultHMAC uses its first 64): to the debug
    // log, once per title (the title ID from the image header's certificate).
    static ULONG logged_title = ~0u;
    if (key_length > 64) {
        const ULONG title = *(const ULONG*)(*(const ULONG*)0x10118 + 8);
        if (title != logged_title) {
            logged_title = title;
            xk_printf("[xc] XcHMAC: key of %u bytes (first 64 used), title %08x, caller %08x\n", key_length, title,
                      (ULONG)__builtin_return_address(0));
        }
    }
    g_vector.HMAC(key, key_length, data1, length1, data2, length2, digest);
}
XK_EXPORT(XcHMAC);
extern "C" ULONG XBOXAPI XcPKEncPublic(PUCHAR public_key, PUCHAR input, PUCHAR output) {
    return g_vector.PKEncPublic(public_key, input, output);
}
XK_EXPORT(XcPKEncPublic);
extern "C" ULONG XBOXAPI XcPKDecPrivate(PUCHAR private_key, PUCHAR input, PUCHAR output) {
    return g_vector.PKDecPrivate(private_key, input, output);
}
XK_EXPORT(XcPKDecPrivate);
extern "C" ULONG XBOXAPI XcPKGetKeyLen(PUCHAR public_key) { return g_vector.PKGetKeyLen(public_key); }
XK_EXPORT(XcPKGetKeyLen);
// A whole-register 0 or 1 (a BOOLEAN in AL alone leaves EAX's upper bits stale).
extern "C" ULONG XBOXAPI XcVerifyPKCS1Signature(PUCHAR signature, PUCHAR public_key, PUCHAR digest) {
    return g_vector.VerifyPKCS1Signature(signature, public_key, digest) ? 1 : 0;
}
XK_EXPORT(XcVerifyPKCS1Signature);
extern "C" ULONG XBOXAPI XcModExp(PULONG result, PULONG base, PULONG exponent, PULONG modulus, ULONG modulus_length) {
    return g_vector.ModExp(result, base, exponent, modulus, modulus_length);
}
XK_EXPORT(XcModExp);
extern "C" VOID XBOXAPI XcDESKeyParity(PUCHAR key, ULONG key_length) { g_vector.DESKeyParity(key, key_length); }
XK_EXPORT(XcDESKeyParity);
extern "C" VOID XBOXAPI XcKeyTable(ULONG cipher, PUCHAR key_table, PUCHAR key) {
    g_vector.KeyTable(cipher, key_table, key);
}
XK_EXPORT(XcKeyTable);
extern "C" VOID XBOXAPI XcBlockCrypt(ULONG cipher, PUCHAR output, PUCHAR input, PUCHAR key_table, ULONG op) {
    g_vector.BlockCrypt(cipher, output, input, key_table, op);
}
XK_EXPORT(XcBlockCrypt);
extern "C" VOID XBOXAPI XcBlockCryptCBC(ULONG cipher, ULONG input_length, PUCHAR output, PUCHAR input, PUCHAR key_table,
                                        ULONG op, PUCHAR feedback) {
    g_vector.BlockCryptCBC(cipher, input_length, output, input, key_table, op, feedback);
}
XK_EXPORT(XcBlockCryptCBC);
extern "C" ULONG XBOXAPI XcCryptService(ULONG op, PVOID args) { return g_vector.CryptService(op, args); }
XK_EXPORT(XcCryptService);
