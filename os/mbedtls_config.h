// mbedTLS, cut down to what a package manager on a microcontroller needs.
//
// Explicit rather than "the defaults minus things": MBEDTLS_CONFIG_FILE REPLACES
// the default configuration wholesale, so a file that only lists differences
// silently disables everything it forgot to mention. This list is derived from
// the Pico SDK's own working configuration, which is the one combination known
// to link against pico_mbedtls and lwIP's altcp glue.
//
// The tuning at the bottom is the part that is ours.

/* Workaround for some mbedtls source files using INT_MAX without including limits.h */
#include <limits.h>

#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT

#define MBEDTLS_SSL_OUT_CONTENT_LEN    2048

#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#define MBEDTLS_HAVE_TIME

#define MBEDTLS_CIPHER_MODE_CBC
// THE CURVES, and this one setting does two jobs that pull in opposite
// directions.
//
// It decides what a certificate may be SIGNED on, and it decides what the
// client OFFERS for the key exchange — mbedtls derives the advertised group
// list from whatever is enabled here, strongest first. There is no way to
// separate them without reaching inside an altcp_tls_config, and lwIP keeps
// that struct private to its own .c file.
//
// So the list is the intersection of what is needed and what is affordable.
//
// Needed: a public CA root is on P-256 or P-384. Trimming to two curves broke
// the bundle immediately and cacerts_test said so — "1 certificate(s) did not
// parse" — because one of the three roots in /os/ca.pem is P-384.
//
// Affordable: on a W board the handshake runs in the TLS pump task on core 0
// (shell/tlspump.cpp), which gives the core back between field multiplications,
// so a curve's cost is now how long a connection takes, not how long the
// console stands still. It used to run in the radio's interrupt, where an
// expensive curve was a reboot; the list was cut for that, and the cut stays,
// since a Pico W handshake is still one to four seconds of arithmetic.
//
// Gone: secp521r1 and brainpoolP512r1, the two most expensive things a server
// could have picked; the Brainpool and Koblitz curves, which no public CA uses;
// and 192/224, which nothing has offered in a decade. What is left is what the
// web actually runs on.
// THE TWO FLAGS THAT DECIDE HOW FAST ELLIPTIC CURVE MATHS IS.
//
// Both are ON by default in mbedtls. This file is a full REPLACEMENT for the
// library's config rather than an addition to it, so anything not repeated here
// is lost — and these two were never repeated.
//
// MBEDTLS_ECP_NIST_OPTIM is the fast modular reduction for the NIST primes.
// Without it every reduction on P-256 and P-384 goes through generic Montgomery
// arithmetic. MBEDTLS_HAVE_ASM is the assembly multiply-accumulate underneath
// the bignum layer; without it, pure C.
//
// Together they are worth several times the speed of a handshake, and the
// handshake is what this device could not finish. en.wikipedia.org sends a
// four-certificate chain needing three P-384 ECDSA verifications on top of the
// key exchange; raw.githubusercontent.com sends three and costs less. That is
// the whole difference between the host that worked and the host that did not.
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_ECP_NIST_OPTIM

#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_KEY_EXCHANGE_RSA_ENABLED
#define MBEDTLS_PKCS1_V15
// MBEDTLS_SHA256_SMALLER is deliberately NOT set. It trades speed for a few
// hundred bytes, and SHA-256 runs over every certificate in a chain — the same
// path that could not finish in time. The curve trim above gave back far more
// flash than this costs.
//
// SHA-512 is another matter: it hashes a few kilobytes once per handshake on a
// SHA-384 suite, a certificate signed with ECDSA-SHA384, or an SSH login's key
// check, next to seconds of curve arithmetic. Unrolled it is 2.8 KB of a Pico W
// slot that had under 8 KB left (build 1083); rolled, about 1.1 KB.
#define MBEDTLS_SHA512_SMALLER
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
// Session tickets, client side: what most servers resume a session with now
// (shell/httptransport.cpp keeps the last session per host and offers it again).
#define MBEDTLS_SSL_SESSION_TICKETS
// The extended master secret (RFC 7627), on by default in mbedTLS and lost here
// because this file replaces the library's config. It binds the session's keys
// to the handshake that made them, which is what makes resuming a session safe
// against a server in the middle (the "triple handshake"); renegotiation, the
// other half of that attack, is off below.
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_AES_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_ERROR_C
#define MBEDTLS_MD_C
#define MBEDTLS_MD5_C
#define MBEDTLS_OID_C
#define MBEDTLS_PKCS5_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_RSA_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA512_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_SRV_C
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_X509_CRT_PARSE_C
// Roots looked up by subject when a handshake needs one (httptransport.cpp,
// ca_lookup), parsed from flash then, instead of all held in RAM.
#define MBEDTLS_X509_TRUSTED_CERTIFICATE_CALLBACK
#define MBEDTLS_X509_USE_C
#define MBEDTLS_AES_FEWER_TABLES

/* TLS 1.2 */
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED

// ECDHE with an RSA CERTIFICATE, which is most of the web.
//
// Without this the client offers exactly two families: static RSA, which every
// modern server refuses because it has no forward secrecy and is gone in TLS
// 1.3, and ECDHE_ECDSA, which needs the server to present an ECDSA
// certificate. So the OS could talk to hosts serving ECDSA and to nothing
// else — raw.githubusercontent.com and api.duckduckgo.com worked, and
// en.wikipedia.org, which serves RSA, had no cipher suite in common and the
// handshake never completed.
//
// That looked like a package bug for four rounds because `search` was the only
// thing reaching an RSA host. `curl` on the same URL from the shell hangs
// identically, which is what finally placed it here rather than in the sandbox.
//
// Everything it needs was already on: ECDH_C, RSA_C, PKCS1_V15,
// X509_CRT_PARSE_C. It is one line because it was one line missing.
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_GCM_C
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ASN1_WRITE_C

#define MBEDTLS_PLATFORM_MS_TIME_ALT

// --- SSH ---------------------------------------------------------------------
//
// Everything SSH needs is already above for HTTPS: Curve25519 and P-256, ECDH,
// ECDSA, RSA with PKCS#1 v1.5, SHA-256/512, HMAC through MD, AES-GCM, CTR_DRBG
// and base64. AES-CTR is done over the ECB block function in sshcrypto.cpp,
// so CIPHER_MODE_CTR is not needed either.
//
// The one addition is deterministic ECDSA (RFC 6979) for the host key's
// signatures. An ECDSA signature made with a nonce that repeats, or that is
// even slightly predictable, gives the private key away, and the nonce would
// otherwise come straight from the random number generator — on a device whose
// only source of entropy is the hardware generator at whatever moment a login
// happens. Deriving the nonce from the key and the message removes that
// dependency entirely. It needs HMAC_DRBG underneath. Measured cost on a
// pico2_w release image: see CHANGELOG (SSH).
#if defined(RPC_HAS_SSH) && RPC_HAS_SSH
#define MBEDTLS_HMAC_DRBG_C
#define MBEDTLS_ECDSA_DETERMINISTIC
#endif

// --- what this build actually needs ----------------------------------------

// SNI is mandatory in practice: a shared host answers with the wrong
// certificate without it, and raw.githubusercontent.com is exactly such a host.
#ifndef MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#endif

// SHA-384. mbedtls 3.x gates it behind its OWN flag rather than folding it into
// SHA512_C, and the SDK's configuration does not set it — so a certificate
// signed with ecdsa-with-SHA384 fails to parse with "unknown signature
// algorithm". ISRG Root X2 is exactly that, and one unparseable certificate
// made the ENTIRE trust store unusable, because lwIP treats any non-zero parse
// result as total failure.
#ifndef MBEDTLS_SHA384_C
#define MBEDTLS_SHA384_C
#endif

// PEM parsing, so the trusted roots can ship as text on the filesystem and be
// replaced without reflashing when a root rotates.
#ifndef MBEDTLS_PEM_PARSE_C
#define MBEDTLS_PEM_PARSE_C
#endif
#ifndef MBEDTLS_BASE64_C
#define MBEDTLS_BASE64_C
#endif

// --- record buffers: the biggest RAM decision here -------------------------
//
// Incoming stays at the full 16 KB. TLS lets a server send records up to that
// size and there is no way to refuse one, so a smaller input buffer works
// against most servers right up until it meets one that does not, and then it
// fails looking like a network fault rather than a configuration choice.
//
// Outgoing is cut hard. The only thing ever sent from here is a GET with four
// headers, and 2 KB is already generous for that.
#undef  MBEDTLS_SSL_IN_CONTENT_LEN
#define MBEDTLS_SSL_IN_CONTENT_LEN      16384
#undef  MBEDTLS_SSL_OUT_CONTENT_LEN
#define MBEDTLS_SSL_OUT_CONTENT_LEN     2048

// MD5: nothing in the OS asks for it (passwords are PBKDF2 over SHA-256, SSH and
// the Bluetooth link use SHA-2), and TLS 1.2's PRF and every suite enabled here use
// SHA-256/384. SHA-1 has to stay: three of the bundled roots (cacerts_test) are
// self-signed with it, and mbedTLS will not parse a certificate whose signature
// algorithm it does not know.
#undef MBEDTLS_MD5_C

// Nothing here ever listens, and none of this is reachable from an outbound GET.
#undef MBEDTLS_SSL_SRV_C
#undef MBEDTLS_SSL_PROTO_DTLS
#undef MBEDTLS_SSL_DTLS_ANTI_REPLAY
#undef MBEDTLS_SSL_DTLS_HELLO_VERIFY
#undef MBEDTLS_SSL_DTLS_CLIENT_PORT_REUSE
#undef MBEDTLS_SSL_DTLS_CONNECTION_ID
#undef MBEDTLS_SSL_RENEGOTIATION
