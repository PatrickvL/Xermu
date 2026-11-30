/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * PatrickvL              Copyright (c) 2026
 */

// Ported from nboxkrnl (PatrickvL fork, branch xermu @ 34e7e7b) src/xc/rc4.cpp;
// see oxkrnl/NOTICE.  XcHMAC stays oxkrnl's own (xc.cpp).

#include "nbox.hpp"


EXPORTNUM(338) extern "C" VOID XBOXAPI XcRC4Key
(
	PUCHAR KeyState,
	ULONG KeyLength,
	PUCHAR Key
)
{
	// RC4 key schedule
	PUCHAR S = KeyState;
	PUCHAR K = Key;

	for (ULONG i = 0; i < 256; i++) {
		S[i] = (UCHAR)i;
	}
	// Store index bytes at S[256] and S[257]
	S[256] = 0;
	S[257] = 0;

	UCHAR j = 0;
	for (ULONG i = 0; i < 256; i++) {
		j = j + S[i] + K[i % KeyLength];
		UCHAR temp = S[i];
		S[i] = S[j];
		S[j] = temp;
	}
}
XK_EXPORT(XcRC4Key);

EXPORTNUM(339) extern "C" VOID XBOXAPI XcRC4Crypt
(
	PUCHAR KeyState,
	ULONG DataLength,
	PUCHAR Data
)
{
	PUCHAR S = KeyState;
	PUCHAR D = Data;
	UCHAR i = S[256];
	UCHAR j = S[257];

	for (ULONG n = 0; n < DataLength; n++) {
		i++;
		j += S[i];
		UCHAR temp = S[i];
		S[i] = S[j];
		S[j] = temp;
		D[n] ^= S[(UCHAR)(S[i] + S[j])];
	}

	S[256] = i;
	S[257] = j;
}
XK_EXPORT(XcRC4Crypt);

EXPORTNUM(344) extern "C" BOOLEAN XBOXAPI XcVerifyPKCS1Signature
(
	PUCHAR Signature,
	PUCHAR PublicKey,
	PUCHAR Digest
)
{
	// Stub: signature verification always succeeds
	return TRUE;
}
XK_EXPORT(XcVerifyPKCS1Signature);

EXPORTNUM(345) extern "C" ULONG XBOXAPI XcModExp
(
	PULONG Result,
	PULONG Base,
	PULONG Exponent,
	PULONG Modulus,
	ULONG ModulusLength
)
{
	// Stub: modular exponentiation (ModulusLength counts 32-bit digits)
	memset(Result, 0, ModulusLength * sizeof(ULONG));
	return 0;
}
XK_EXPORT(XcModExp);

// Odd parity in every key byte (FIPS 46-3: bit 0 of each byte is its parity
// bit).
EXPORTNUM(346) extern "C" VOID XBOXAPI XcDESKeyParity
(
	PUCHAR pbKey,
	ULONG dwKeyLength
)
{
	for (ULONG i = 0; i < dwKeyLength; i++) {
		UCHAR b = pbKey[i] & 0xFE;
		UCHAR ones = 0;
		for (UCHAR v = b; v; v >>= 1) {
			ones += v & 1;
		}
		pbKey[i] = (UCHAR)(b | ((ones & 1) ? 0 : 1));
	}
}
XK_EXPORT(XcDESKeyParity);

EXPORTNUM(347) extern "C" VOID XBOXAPI XcKeyTable
(
	ULONG dwCipher,
	PUCHAR pKeyTable,
	PUCHAR pbKey
)
{
	// Stub: DES key table generation
}
XK_EXPORT(XcKeyTable);

EXPORTNUM(349) extern "C" VOID XBOXAPI XcBlockCryptCBC
(
	ULONG dwCipher,
	ULONG dwInputLength,
	PUCHAR pbOutput,
	PUCHAR pbInput,
	PUCHAR pKeyTable,
	ULONG dwOp,
	PUCHAR pbFeedback
)
{
	// Stub: block cipher CBC mode
	memmove(pbOutput, pbInput, dwInputLength);
}
XK_EXPORT(XcBlockCryptCBC);
