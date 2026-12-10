# `Std.Crypto.Asymmetric.Hpke`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import `Std.Crypto.Asymmetric.Hpke` to use this module. The [package specification](Stdlib-Design#218-stdcryptoasymmetric) describes the supported profile. The [source](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra) defines the implementation.

## Exported declarations

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Hpke** · [`export const Kem = enum ( DhKemP256HkdfSha256, DhKemP384HkdfSha384, DhKemP521HkdfSha512, DhKemX25519HkdfSha256, DhKemX448HkdfSha512 )`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L40)
  The KEMs of RFC 9180, section 7.1. Since 0.3.0.
- **Hpke** · [`export const Kdf = enum (HkdfSha256, HkdfSha384, HkdfSha512)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L47)
  The KDFs of RFC 9180, section 7.2. Since 0.3.0.
- **Hpke** · [`export const Aead = enum (Aes128Gcm, Aes256Gcm, ChaCha20Poly1305, ExportOnly)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L50)
  The AEADs of RFC 9180, section 7.3. Since 0.3.0.
- **Hpke** · [`export const Mode = enum (Base, Psk, Auth, AuthPsk)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L53)
  The modes of RFC 9180, section 5. Since 0.3.0.
- **Hpke** · [`export let kem_id = func(kem: Kem) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L57)
  The KEM's identifier: 0x0010, 0x0011, 0x0012, 0x0020 or 0x0021. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke** · [`export let kdf_id = func(kdf: Kdf) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L67)
  The KDF's identifier: 1, 2 or 3. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke** · [`export let aead_id = func(aead: Aead) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L75)
  The AEAD's identifier: 1, 2, 3 or 0xFFFF. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke** · [`export let public_key_length = func(kem: Kem) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L110)
  Npk (and Nenc). Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke** · [`export let private_key_length = func(kem: Kem) -> int`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L120)
  Nsk. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke** · [`export const HpkePublicKey = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L196)
  An HPKE public key: SerializePublicKey of RFC 9180, section 7.1.1 (an uncompressed SEC1 point, or the X25519 or X448 bytes). Equal keys have equal KEMs and bytes. Since 0.3.0.
- **Hpke.HpkePublicKey** · [`export last kem: Kem`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L198)
  The KEM.
- **Hpke.HpkePublicKey** · [`export const init = func(key_kem: Kem, bytes: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L203)
  Checks and copies the encoding; a wrong length or a P-curve encoding that is not an uncompressed point of the curve traps (use `parse_public_key` for outside input).
- **Hpke.HpkePublicKey** · [`export const to_bytes = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L215)
  A copy of the encoding. Tagged `.NoDiscard`.
- **Hpke.HpkePublicKey** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L217)
- **Hpke.HpkePublicKey** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L224)
- **Hpke.HpkePublicKey** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L232)
- **Hpke** · [`export const HpkePrivateKey = class implements PrivateKey<DhKem>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L254)
  An HPKE private key (Nsk bytes in secret memory) with its public key. `to_string` never prints it. Since 0.3.0.
- **Hpke.HpkePrivateKey** · [`export last kem: Kem`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L256)
  The KEM.
- **Hpke.HpkePrivateKey** · [`export const init = func(key_kem: Kem, bytes: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L262)
  The key of its Nsk bytes (for a P-curve, a scalar from 1 to n - 1). Another length or scalar traps (use `parse_private_key` for outside input).
- **Hpke.HpkePrivateKey** · [`export const expose = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L274)
- **Hpke.HpkePrivateKey** · [`export const wipe = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L275)
- **Hpke.HpkePrivateKey** · [`export const is_wiped = func -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L276)
- **Hpke.HpkePrivateKey** · [`export const lock = func`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L277)
- **Hpke.HpkePrivateKey** · [`export const public_key_bytes = func -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L278)
- **Hpke.HpkePrivateKey** · [`export const public_key = func -> HpkePublicKey`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L282)
  The matching public key. Tagged `.NoDiscard`.
- **Hpke.HpkePrivateKey** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L285)
  A fixed placeholder, never the key.
- **Hpke** · [`export let derive_key_pair = func(kem: Kem, ikm: uint8[list]) -> HpkePrivateKey`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L341)
  DeriveKeyPair of RFC 9180, section 7.1.3, from input keying material (at least Nsk bytes are recommended). A P-curve derivation that finds no scalar in 256 candidates, which has negligible probability, traps. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke** · [`export let generate_key_pair = func(kem: Kem) -> Result<HpkePrivateKey>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L369)
  A new key pair from Nsk bytes of `Entropy.os_bytes`, or of the given generator, through DeriveKeyPair. Fails when the entropy source fails. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke** · [`export let parse_public_key = func(kem: Kem, bytes: uint8[list]) -> Result<HpkePublicKey>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L390)
  A public key from outside the program. A wrong length or a P-curve encoding that is not an uncompressed point of the curve is `Custom` code `crypto.invalid_key`. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke** · [`export let parse_private_key = func(kem: Kem, bytes: uint8[list]) -> Result<HpkePrivateKey>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L400)
  A private key from outside the program. A wrong length or a P-curve scalar outside 1 to n - 1 is `Custom` code `crypto.invalid_key`. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke** · [`export const DhKem = class implements KeyEncapsulation<HpkePublicKey, HpkePrivateKey, SecretBytes, uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L410)
  A DHKEM of RFC 9180, section 4.1, as a `KeyEncapsulation`: the ciphertext is `enc`, the serialized ephemeral public key, and the shared secret has Nsecret bytes. Since 0.3.0.
- **Hpke.DhKem** · [`export last kem: Kem`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L412)
  The KEM.
- **Hpke.DhKem** · [`export const init = func(key_kem: Kem)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L417)
  The KEM with ephemeral keys from `Entropy.os_bytes`, or from the given generator.
- **Hpke.DhKem** · [`export const algorithm = func -> Algorithm`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L433)
  `Algorithm.Hpke`.
- **Hpke.DhKem** · [`export const ephemeral_key = func -> Result<HpkePrivateKey>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L437)
  A fresh ephemeral key pair. Tagged `.NoDiscard`.
- **Hpke.DhKem** · [`export const encapsulate_with = func(public_key: HpkePublicKey, ephemeral: HpkePrivateKey) -> Result<Encapsulation<SecretBytes, uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L442)
  Encap(pkR) with the given ephemeral key. An X25519 or X448 key that gives an all-zero secret is `Custom` code `crypto.key_agreement`. Keys of another KEM trap. Tagged `.NoDiscard`.
- **Hpke.DhKem** · [`export const auth_encapsulate_with = func(public_key: HpkePublicKey, sender: HpkePrivateKey, ephemeral: HpkePrivateKey) -> Result<Encapsulation<SecretBytes, uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L456)
  AuthEncap(pkR, skS) with the given ephemeral key. Tagged `.NoDiscard`.
- **Hpke.DhKem** · [`export const try_encapsulate = func(public_key: HpkePublicKey) -> Result<Encapsulation<SecretBytes, uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L473)
  Encap(pkR) with a fresh ephemeral key. Fails on an entropy failure or a bad X25519/X448 key. Tagged `.NoDiscard`.
- **Hpke.DhKem** · [`export const try_auth_encapsulate = func(public_key: HpkePublicKey, sender: HpkePrivateKey) -> Result<Encapsulation<SecretBytes, uint8[list]>>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L486)
  AuthEncap(pkR, skS) with a fresh ephemeral key. Tagged `.NoDiscard`.
- **Hpke.DhKem** · [`export const encapsulate = func(public_key: HpkePublicKey) -> Encapsulation<SecretBytes, uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L500)
  Encap(pkR) with a fresh ephemeral key. Traps with `unavailable: ...` when `try_encapsulate` fails (an entropy failure, or an X25519/X448 key that gives an all-zero secret).
- **Hpke.DhKem** · [`export const decapsulate = func(private_key: HpkePrivateKey, ciphertext: uint8[list]) -> Result<SecretBytes>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L513)
  Decap(enc, skR). A malformed `enc` or a failed Diffie-Hellman is `Custom` code `crypto.invalid_ciphertext`.
- **Hpke.DhKem** · [`export const auth_decapsulate = func(private_key: HpkePrivateKey, ciphertext: uint8[list], sender: HpkePublicKey) -> Result<SecretBytes>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L527)
  AuthDecap(enc, skR, pkS). Tagged `.NoDiscard`.
- **Hpke.DhKem** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L557)
- **Hpke** · [`export const SenderContext = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L618)
  The sender's context: `enc` for the recipient, `seal` in order, and `export_secret`. Since 0.3.0.
- **Hpke.SenderContext** · [`export last enc: uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L620)
  The encapsulated key to send with the messages.
- **Hpke.SenderContext** · [`export let sequence: int64 = 0 { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L623)
  The number of messages sealed so far.
- **Hpke.SenderContext** · [`export const init = func(encapsulated: uint8[list], keys: Schedule)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L626)
- **Hpke.SenderContext** · [`export const seal = func(aad: uint8[list], plaintext: uint8[list]) -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L633)
  The ciphertext of the next message. An export-only context traps. Tagged `.NoDiscard`.
- **Hpke.SenderContext** · [`export const export_secret = func(exporter_context: uint8[list], length: int) -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L641)
  `length` bytes of exported secret for the context string (at most 255 Nh bytes). Tagged `.NoDiscard`.
- **Hpke.SenderContext** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L644)
- **Hpke** · [`export const ReceiverContext = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L649)
  The recipient's context: `open` in order, and `export_secret`. Since 0.3.0.
- **Hpke.ReceiverContext** · [`export let sequence: int64 = 0 { get }`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L652)
  The number of messages opened so far.
- **Hpke.ReceiverContext** · [`export const init = func(keys: Schedule)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L655)
- **Hpke.ReceiverContext** · [`export const open = func(aad: uint8[list], ciphertext: uint8[list]) -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L662)
  The plaintext of the next message, or `Custom` code `crypto.authentication`; a failure does not advance the sequence number. An export-only context traps. Tagged `.NoDiscard`.
- **Hpke.ReceiverContext** · [`export const export_secret = func(exporter_context: uint8[list], length: int) -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L676)
  `length` bytes of exported secret for the context string (at most 255 Nh bytes). Tagged `.NoDiscard`.
- **Hpke.ReceiverContext** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L679)
- **Hpke** · [`export const SealedMessage = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L684)
  The output of the single-shot `seal`: `enc` and the ciphertext. Since 0.3.0.
- **Hpke.SealedMessage** · [`export last enc: uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L685)
- **Hpke.SealedMessage** · [`export last ciphertext: uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L686)
- **Hpke.SealedMessage** · [`export const init = func(encapsulated: uint8[list], sealed_bytes: uint8[list])`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L688)
- **Hpke.SealedMessage** · [`export override const equals = func(other: class) -> bool`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L696)
  Whether both the encapsulation and ciphertext bytes match. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke.SealedMessage** · [`export override const hash_code = func -> uint32`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L706)
  A hash of both byte sequences, including their lengths. Tagged `.NoDiscard`. Since 0.3.0.
- **Hpke.SealedMessage** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L717)
- **Hpke** · [`export const Suite = class`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L723)
  An HPKE ciphersuite (KEM, KDF, AEAD). Since 0.3.0.
- **Hpke.Suite** · [`export last kem: Kem`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L724)
- **Hpke.Suite** · [`export last kdf: Kdf`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L725)
- **Hpke.Suite** · [`export last aead: Aead`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L726)
- **Hpke.Suite** · [`export const init = func(suite_kem: Kem, suite_kdf: Kdf, suite_aead: Aead)`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L730)
  The suite, with ephemeral keys from `Entropy.os_bytes` or from the given generator.
- **Hpke.Suite** · [`export const key_encapsulation = func -> DhKem`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L762)
  The DHKEM of the suite. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_sender_with = func(mode: Mode, public_key: HpkePublicKey, info: uint8[list], psk: uint8[list], psk_id: uint8[list], sender: HpkePrivateKey[list], ephemeral: HpkePrivateKey) -> Result<SenderContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L800)
  SetupS of any mode with the given ephemeral key: `psk` and `psk_id` are empty in the base and auth modes, and `sender` holds the sender's key in the auth modes (and is empty otherwise). Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_sender = func(mode: Mode, public_key: HpkePublicKey, info: uint8[list], psk: uint8[list], psk_id: uint8[list], sender: HpkePrivateKey[list]) -> Result<SenderContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L821)
  SetupS of any mode with a fresh ephemeral key (see `setup_sender_with`). Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_base_sender = func(public_key: HpkePublicKey, info: uint8[list]) -> Result<SenderContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L835)
  SetupBaseS. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_psk_sender = func(public_key: HpkePublicKey, info: uint8[list], psk: uint8[list], psk_id: uint8[list]) -> Result<SenderContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L840)
  SetupPSKS. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_auth_sender = func(public_key: HpkePublicKey, info: uint8[list], sender: HpkePrivateKey) -> Result<SenderContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L845)
  SetupAuthS. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_auth_psk_sender = func(public_key: HpkePublicKey, info: uint8[list], psk: uint8[list], psk_id: uint8[list], sender: HpkePrivateKey) -> Result<SenderContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L850)
  SetupAuthPSKS. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_receiver = func(mode: Mode, enc: uint8[list], private_key: HpkePrivateKey, info: uint8[list], psk: uint8[list], psk_id: uint8[list], sender: HpkePublicKey[list]) -> Result<ReceiverContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L857)
  SetupR of any mode: `sender` holds the sender's public key in the auth modes (and is empty otherwise). A malformed `enc` or a failed Diffie-Hellman is `Custom` code `crypto.invalid_ciphertext`. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_base_receiver = func(enc: uint8[list], private_key: HpkePrivateKey, info: uint8[list]) -> Result<ReceiverContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L876)
  SetupBaseR. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_psk_receiver = func(enc: uint8[list], private_key: HpkePrivateKey, info: uint8[list], psk: uint8[list], psk_id: uint8[list]) -> Result<ReceiverContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L881)
  SetupPSKR. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_auth_receiver = func(enc: uint8[list], private_key: HpkePrivateKey, info: uint8[list], sender: HpkePublicKey) -> Result<ReceiverContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L887)
  SetupAuthR. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const setup_auth_psk_receiver = func(enc: uint8[list], private_key: HpkePrivateKey, info: uint8[list], psk: uint8[list], psk_id: uint8[list], sender: HpkePublicKey) -> Result<ReceiverContext>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L893)
  SetupAuthPSKR. Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const seal = func(public_key: HpkePublicKey, info: uint8[list], aad: uint8[list], plaintext: uint8[list]) -> Result<SealedMessage>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L899)
  Single-shot base-mode encryption (RFC 9180, section 6.1). Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export const open = func(enc: uint8[list], private_key: HpkePrivateKey, info: uint8[list], aad: uint8[list], ciphertext: uint8[list]) -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L913)
  Single-shot base-mode decryption (RFC 9180, section 6.1). Tagged `.NoDiscard`.
- **Hpke.Suite** · [`export override const to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/crypto/asymmetric/hpke.nra#L925)
<!-- END SOURCE API -->

## Shared contracts

- [`Std.Crypto` contracts and runtime guarantees](Stdlib-Design#21-stdcrypto)
- [Failure and resource handling](Stdlib-Design#5-core-contracts)
