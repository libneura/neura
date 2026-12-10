# `Std.Net.Tls.Acme`

[Standard library index](Stdlib) · [Standard library specification](Stdlib-Design) · [Language status](Status)

Import this module as `Std.Net.Tls.Acme`. Its [source](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra) defines the shipped declarations. The [declaration reference](#exported-declarations) lists its exported members and links each declaration to its source.

## API and shared contracts

- [Exported declarations for `Std.Net.Tls.Acme`](#exported-declarations)
- [The `Std.Net` contracts and packages](Stdlib-Design#114-stdnet)
- [Failure, equality, ordering, iteration, and resource contracts](Stdlib-Design#5-core-contracts)
- [Behavior details and verification limits](Stdlib-Design#18-behavior-details)

## Exported declarations

These declarations are extracted from the module source. Notes reproduce adjacent source comments; an absent note does not imply the member has no preconditions or failures. Follow the source links for implementation details. Inherited members are described with their declaring type.

<!-- BEGIN SOURCE API -->
The following public declarations are taken from the module source; each links to its definition. Notes reproduce adjacent source comments where present. Inherited members are documented on their declaring types. Consult the contracts and source for behavior, preconditions, and failures that are not stated here.

- **Acme** · [`export let ChallengeType = enum (Http01, Dns01, TlsAlpn01)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L54)
  The challenge types of RFC 8555 section 8 and RFC 8737.
- **Acme** · [`export const AcmeTlsAlpn: string = "acme-tls/1"`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L57)
  The ALPN protocol of TLS-ALPN-01 (RFC 8737 section 6.2).
- **Acme** · [`export let type_name = func(challenge: ChallengeType) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L61)
  The wire name of a challenge type: "http-01", "dns-01" or "tls-alpn-01". Tagged `.Pure`.
- **Acme** · [`export let rsa_thumbprint = func(modulus: string, exponent: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L68)
  The RFC 7638 thumbprint of an RSA public key given as the base64url `n` and `e` members: base64url(SHA-256 of `{"e":..,"kty":"RSA","n":..}`). Each member must be non-empty canonical base64url without padding whose integer has no leading zero octet (RFC 7518 section 6.3.1); otherwise `acme.key`. Tagged `.NoDiscard`.
- **Acme** · [`export let ec_thumbprint = func(curve: string, x: string, y: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L79)
  The RFC 7638 thumbprint of an EC public key given as `crv` and the base64url `x` and `y` members: base64url(SHA-256 of `{"crv":..,"kty":"EC","x":..,"y":..}`). The curve must be P-256, P-384 or P-521 and each coordinate canonical base64url without padding of 32, 48 or 66 bytes (RFC 7518 section 6.2.1); otherwise `acme.key`. Tagged `.NoDiscard`.
- **Acme** · [`export let key_authorization = func(token: string, thumbprint: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L88)
  The key authorization `token.thumbprint` (RFC 8555 section 8.1). Tagged `.NoDiscard`.
- **Acme** · [`export let http01_path = func(token: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L96)
  The HTTP-01 resource path `/.well-known/acme-challenge/<token>` (RFC 8555 section 8.3); the response body is the key authorization. Tagged `.NoDiscard`.
- **Acme** · [`export let dns01_record_name = func(domain: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L106)
  The DNS-01 record name `_acme-challenge.<domain>` (RFC 8555 section 8.4). A leading `*.` of a wildcard identifier is removed first. The rest must be a host name of letters, digits and hyphens, each label 1 to 63 bytes, with no trailing dot, and the record name at most 253 bytes; otherwise `acme.identifier`. Tagged `.NoDiscard`.
- **Acme** · [`export let dns01_txt_value = func(key_authorization: string) -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L120)
  The DNS-01 TXT value: base64url(SHA-256(key authorization)) (RFC 8555 section 8.4). Tagged `.NoDiscard`.
- **Acme** · [`export let tls_alpn01_extension_value = func(key_authorization: string) -> uint8[list]`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L125)
  The DER `extnValue` of the TLS-ALPN-01 `acmeIdentifier` extension: OCTET STRING (tag 4, length 32) of SHA-256(key authorization) (RFC 8737 section 3). Tagged `.NoDiscard`.
- **Acme** · [`export let HttpsTransport = class implements http.Transport`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L138)
  A verified, non-redirecting HTTP/1.1 transport for ACME. An empty CA file uses system trust. Tagged `.Final`. Since 0.3.1.
- **Acme.HttpsTransport** · [`export let init = func(ca_file: string = "")`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L141)
- **Acme.HttpsTransport** · [`export let fetch = func(request: http.ClientRequest) -> Result<http.Response>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L145)
- **Acme** · [`export let AccountSigner = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L280)
  An asymmetric account signing key. `sign` returns raw JOSE signature bytes for its algorithm. Tagged `.Final`. Since 0.3.1.
- **Acme.AccountSigner** · [`export last algorithm: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L281)
- **Acme.AccountSigner** · [`export last public_jwk: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L282)
- **Acme.AccountSigner** · [`export last sign: func(uint8[list]) -> Result<uint8[list]>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L283)
- **Acme.AccountSigner** · [`export let init = func(alg: string, jwk: string, sign_input: func(uint8[list]) -> Result<uint8[list]>)`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L285)
- **Acme** · [`export let AcmeClient = class`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L324)
  An ACME client bound to one HTTPS directory, verified transport and signing identity. Tagged `.Final`, `.NotThreadSafe`.
- **Acme.AcmeClient** · [`export last directory_url: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L326)
  The ACME directory URL.
- **Acme.AcmeClient** · [`export last account_thumbprint: string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L328)
  The RFC 7638 thumbprint of the account key.
- **Acme.AcmeClient** · [`export let init = func(directory: string, thumbprint: string, https: http.Transport? = nil, signing_key: AccountSigner? = nil, account: string = "")`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L340)
  A client for `directory`. The network methods need an account signer. Set `account` to resume a prior account; orders placed by another client object are not known to this one.
- **Acme.AcmeClient** · [`export let key_authorization_for = func(token: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L352)
  The key authorization for `token` with this client's account key. The token must belong to a challenge of an authorization fetched with `fetch_authorization`; otherwise `acme.challenge`. Tagged `.NoDiscard`.
- **Acme.AcmeClient** · [`export let register_account = func(contacts: string[list], terms_agreed: bool) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L364)
  Registers or finds the account (RFC 8555 section 7.3) and remembers and returns its URL. Tagged `.NoDiscard`.
- **Acme.AcmeClient** · [`export let new_order = func(domains: string[list]) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L382)
  Places an order for DNS identifiers (section 7.4) and returns the order URL. Each identifier must be a host name, optionally with a leading `*.`, and appear once. The order the server returns must list exactly these identifiers (ASCII case ignored) and one to that many authorization URLs; otherwise `acme.order`. Tagged `.NoDiscard`.
- **Acme.AcmeClient** · [`export let fetch_resource = func(url: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L430)
  Fetches an account-owned ACME resource using POST-as-GET, such as the state of an order. Use `fetch_authorization` for an authorization whose challenges are to be answered. Tagged `.NoDiscard`. Since 0.3.1.
- **Acme.AcmeClient** · [`export let fetch_authorization = func(authorization_url: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L436)
  Fetches an authorization of an order this client placed (section 7.5) and remembers its challenges. The URL must be one the order listed and the identifier, with `"*."` when `wildcard` is true, one of the order's; otherwise `acme.authorization`. Tagged `.NoDiscard`. Since 0.3.1.
- **Acme.AcmeClient** · [`export let respond_to_challenge = func(challenge_url: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L482)
  Tells the server a challenge is ready (section 7.5.1) and returns the resource body. The URL must be a challenge of an authorization fetched with `fetch_authorization`; otherwise `acme.challenge`. Tagged `.NoDiscard`.
- **Acme.AcmeClient** · [`export let finalize = func(order_url: string, csr_der: uint8[list]) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L496)
  Submits a DER certificate signing request (section 7.4) for an order this client placed. The order is fetched first: it must still list the requested identifiers and have the status `ready`; otherwise `acme.order`. The request's public key is remembered for `download_certificate` before the request is sent, so a lost answer can be followed by polling and the download. Tagged `.NoDiscard`.
- **Acme.AcmeClient** · [`export let download_certificate = func(order_url: string) -> Result<string>`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L526)
  Downloads the certificate of an order this client finalized (section 7.4.2): the order is fetched, must have the status `valid`, and its `certificate` URL is read using POST-as-GET. The leaf must carry the public key of the certificate request, not be a CA, and name in its subjectAltName exactly the order's DNS identifiers (ASCII case ignored); each certificate's issuer must be the next one's subject and its signature verify under the next one's key; at most 10 PEM blocks. Returns only the CERTIFICATE blocks, re-encoded, leaf first. Any other result is an `acme.order` or `acme.certificate` error. Tagged `.NoDiscard`.
- **Acme.AcmeClient** · [`export override let to_string = func -> string`](https://github.com/libneura/neura/blob/main/stdlib/std/net/tls/acme.nra#L538)
  Text such as "AcmeClient(https://ca.example/directory)".
<!-- END SOURCE API -->

## Detailed contracts

Set an account signer to use the ACME directory, account, order, challenge, finalization and download calls. The default transport verifies HTTPS against system trust. Pass `HttpsTransport(ca_file)` for a private CA, or supply a transport that verifies peers and rejects redirects. Resource URLs stay on the directory origin. The client signs JWS requests, retries one `badNonce` response and leaves challenge provisioning and status polling to the caller; it never reads `Retry-After` and never waits.

The client acts only on orders it placed. `new_order` fails unless the CA's order lists exactly the requested names. `fetch_authorization` accepts only an authorization URL of one of those orders whose identifier is one of the order's, and `key_authorization_for` and `respond_to_challenge` work only for the tokens and challenges it returned. `finalize` requires the order's status to be `ready`. `download_certificate` takes the order URL, requires status `valid`, and checks the chain the CA returns: the leaf carries the key of the finalized request and exactly the order's DNS names and is not a CA certificate, each certificate is issued and signed by the next, and at most 10 PEM blocks are read. It returns only the certificate blocks, leaf first.

`rsa_thumbprint` and `ec_thumbprint` accept only canonical, unpadded base64url members: RSA members without a leading zero byte, and P-256, P-384 or P-521 coordinates of 32, 48 or 66 bytes (`acme.key`). `dns01_record_name` removes a leading `*.` (RFC 8555, section 8.4) and accepts only a host name (`acme.identifier`). An ES256, ES384 or ES512 signature must be 64, 96 or 132 bytes and an RSA signature as long as the modulus (`acme.signature`).

See [section 11.4 `Std.Net`](Stdlib-Design#114-stdnet) and the source comments for the complete module contract.
