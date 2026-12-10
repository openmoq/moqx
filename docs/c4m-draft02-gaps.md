# C4M draft-02 implementation gaps

This compares the implementation with the checked-in
[`draft-ietf-moq-c4m-02.txt`](ref/draft-ietf-moq-c4m-02.txt). It is a gap list,
not a claim of draft conformance.

## Implemented coverage

The current implementation supports tagged COSE_Mac0 with HMAC-SHA256 and
tagged COSE_Sign1 with ES256, draft-02 action IDs, `moqt` scope matching,
expiration and not-before checks, `aud`/`iss` validation against per-service
configuration, `catreplay` 1 connection binding, DPoP (`cnf`, `catdpop`, and
per-action ES256 proofs), and the draft's Appendix private-use claim labels. ES256 public-key verification and issuer signing address
[moqx issue #971](https://github.com/openmoq/moqx/issues/971). The legacy
CAT4MOQ wire format is no longer accepted.

Catapult v1.0.0 supplies cryptographic primitives. Its older token codec is not
used for draft-02 parsing; ES256 DER signatures are adapted to COSE's fixed
64-byte signature representation.

## Protocol gaps

| Draft requirement or behavior | Current behavior | Work needed |
|---|---|---|
| Standard CWT claim validation (draft §8.2.1) | `exp`, `nbf` enforced. `aud` and `iss` are validated against the per-service `audiences`/`issuers` config; a token with `aud` is rejected when no audience is configured. `sub`, `iat`, and `cti` remain informational unless `strict_claims` is enabled. | Decide whether `sub` needs relay-side meaning. Other unimplemented claims stay rejected. |
| `moqt-reval` processing (draft §2.2) | Implemented for intervals at or above `min_revalidation_interval_seconds` (default 10; 0 rejects all such tokens). The relay arms one timer for the authorizing token's expiry and then ends only the affected action: subscribe (PUBLISH_DONE `UNAUTHORIZED`), fetch (reset `EXPIRED_AUTH_TOKEN`, or `CANCELLED` before draft 18), subscribe_namespace, subscribe_tracks, publish_namespace (cancel), and publish (relay unsubscribes from the publisher; the timer starts when the session awaits the PUBLISH reply). A SUBSCRIBE or FETCH that completes after the deadline is refused with `EXPIRED_AUTH_TOKEN`, and a token in REQUEST_UPDATE that covers the action moves its deadline once the update succeeds. The relay refuses every REQUEST_UPDATE for SUBSCRIBE_NAMESPACE and SUBSCRIBE_TRACKS, so those keep their original deadline. Not revalidated: the session itself. Unit-tested with mock handles and a real timer. Live (moqxr publisher, draft 18): `publish_namespace` revalidation withdrew the namespace and ended the publisher's track within milliseconds of expiry (the subscriber's stream ended with it); `publish` and the other actions have not been run live (moqxr sent no PUBLISH in the mode tried, and moqtextclient cannot carry binary tokens on a request). Ending a `publish_namespace` or `subscribe_tracks` also ends the SUBSCRIBEs or PUBLISHes the relay sent that session under it (including under sub-namespaces, unless another request from the session still covers them); PUBLISHes a publisher sent end with their own `publish` authorization. | Decide whether an expired `setup` token should close the session. The only time-varying check is expiry, since keys are static, so key rotation would need a hook if keys ever reload. The `moqt-reval` label is still the private-use placeholder. |
| `catreplay` processing (draft §3) | Value 1 is enforced: requires `cti` and `exp`, binds the token to the first connection that presents a validly signed copy, allows reuse there, and refuses other connections until expiry. State is in-memory per service, bounded, not persisted or shared across relays or restarts. Value 2 is rejected. | Decide whether replay state must survive restarts or be shared across relay instances, and whether value 2 should map to value 1. |
| DPoP (draft §4) | Implemented for ES256 (MUST), ES384 and EdDSA/Ed25519 (SHOULD) proofs: `cnf` `ckt`/`jkt`, `catdpop` window and replay, COSE_Sign1 proof checks (typ, kccs key vs cnf thumbprint, signature, `ath`, `iat` window, exact `actx` action/namespace/track), enforced at SETUP and on every action including session-granted ones. `actx`/`ath` labels (-65539/-65540) and the proof token type (17) are provisional because the draft assigns neither and ships no proof vectors. Ed448 and other curves are not supported. ES384 and EdDSA were added without draft vectors; the thumbprints are checked against RFC 9679 and RFC 8037 vectors and the proofs round-trip only against moqx's own signer. | Adopt final labels and proof carriage when assigned; extend interoperability runs beyond moqxr publish actions. The moqxr publisher's `c4m-02` auth profile interoperates: `ckt` on drafts 16, 18 and 22 over raw QUIC and WebTransport, `jkt` on draft 18, with proofs verified at SETUP and on publish actions. |
| Composite claims (draft §2.1.1 and Appendix A.6) | Unsupported and rejected. Blocked: the `or`/`and`/`nor` claim keys are unassigned, the appendix vectors encode all three as key `0` (not a valid claim key) and distinguish them only by test metadata, and the semantics come from the external draft-lemmons-cose-composite-claims, which is not in the repo. | Implement once keys are allocated and the composite draft is available to review. |
| Algorithm coverage | Tokens: HMAC-SHA256 and ES256, the only two the draft defines (appendix: COSE_Mac0/HMAC-SHA256 and COSE_Sign1/ES256). DPoP proofs: ES256, ES384, EdDSA (Ed25519). PS256 tokens are not implemented; the draft does not define them, so this is not a conformance gap. | Add PS256 (or other CAT algorithms) only if a deployment needs them; catapult already provides `Ps256Algorithm` for the verifier side, and issuer support would be needed too. |
| Claim-label allocation | `moqt` and `moqt-reval` use Appendix private-use placeholders `-65537` and `-65538`; they are not assigned registry values. | Update the constants and interoperability vectors when the draft assigns final labels. Tokens using different labels will not interoperate with this build. |
| CWT encoding coverage | Decoder accepts definite-length CBOR and enforces local token/scope/namespace limits. Floating-point NumericDates and unsupported forms are rejected. | Check these restrictions against deployment interoperability needs and broaden only where the relevant CWT/COSE requirements permit it. |

## Error codes

- A request carrying an expired token fails with request error `EXPIRED_AUTH_TOKEN`
  (0x5); other refusals stay `UNAUTHORIZED`. Request error codes are sent unchanged
  in every draft by moxygen, so drafts 16, 18 and 22 behave the same; draft 22's
  text was not available to check. A token that cannot be decoded fails with
  `MALFORMED_AUTH_TOKEN` (0x4). A bad signature, an unsupported claim, or no token
  stays `UNAUTHORIZED`: the draft's "otherwise invalid" wording could be read to
  cover a bad signature too, but its code description is about serialization.
- Revalidation endings use PUBLISH_DONE `UNAUTHORIZED` (the draft's code for a
  subscriber that is no longer authorized; `EXPIRED` means the SUBSCRIBE_OK timeout)
  and, for fetch, stream reset `EXPIRED_AUTH_TOKEN` (0x7) from draft 18 or `CANCELLED` before it.

## Known limitations

- Expiry of a `subscribe_tracks` token ends the SUBSCRIBE_TRACKS but not the
  subscriptions it already started. Draft §2.2 can be read to require ending
  them too.
- A REQUEST_UPDATE carrying `TRACK_NAMESPACE_PREFIX` is refused with
  `NOT_SUPPORTED`.
- A fill that moxygen splits off from coalesced updates carries no token, so it
  is checked against session grants only.
  [openmoq/moxygen#651](https://github.com/openmoq/moxygen/pull/651) stops the
  coalescing; remove this entry and the matching text in
  [`config.md`](config.md) once moqx builds with it.

## Integration and evidence gaps

- DPoP has unit coverage, including the draft's published `jkt` vector and the
  RFC 9679 and RFC 8037 thumbprint vectors. Positive runs have passed against
  the moqxr publisher's `c4m-02` auth profile, and no proof, a wrong key and JWT
  proofs were refused.
- Revalidation has been run live for `publish_namespace` only (moqxr publisher,
  draft 18, HMAC).
- A live HMAC run with the moqxr publisher (draft 18, WebTransport, token type
  1) rejected unauthenticated and wrong-namespace publishers and delivered media
  from a correctly scoped one. Its subscriber used `anonymous_claim`, because
  the client could not send a setup token. ES256 and other drafts were not
  exercised in that run.
- Sanitizer runs use a prebuilt, uninstrumented moxygen, so they do not cover
  moxygen internals.
- The implementation is not full draft-02 conformance while the protocol items
  above remain unsupported. Unsupported authorization restrictions are rejected
  rather than silently ignored.
