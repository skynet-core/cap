//! cap toolchain-server signing.
//!
//! Reproduces the exact ed25519 minisig format that `cap.toolchain.catalog`
//! verifies (the M0 catalog-signature convention): a raw ed25519 signature
//! over the exact catalog bytes, a key id of `SHA-512(public key)[0:8]`, and
//! a minisig file of one comment line (prefixed `untrusted comment:`) plus
//! one `base64(signature[64] || key_id[8])` line. ed25519 is deterministic
//! (RFC 8032), so signing the same bytes with the same seed yields the same
//! signature the openssl-based `make-m0-bundle.sh` produces.

use base64::Engine as _;
use ed25519_dalek::{Signer as _, SigningKey};
use sha2::{Digest as _, Sha512};

/// The comment prefix cap's minisig parser requires.
pub const COMMENT_PREFIX: &str = "untrusted comment:";

/// Sign `catalog` bytes with a 32-byte ed25519 seed and return the full
/// minisig file content (comment line + base64 payload line, each
/// LF-terminated). The payload is `signature[64] || key_id[8]`, base64.
#[must_use]
pub fn sign_catalog_minisig(catalog: &[u8], seed: &[u8; 32]) -> String {
    let signing_key = SigningKey::from_bytes(seed);
    let signature = signing_key.sign(catalog);
    let public = signing_key.verifying_key().to_bytes();
    let key_id = &Sha512::digest(public)[..8];
    let mut payload = Vec::with_capacity(72);
    payload.extend_from_slice(&signature.to_bytes());
    payload.extend_from_slice(key_id);
    let b64 = base64::engine::general_purpose::STANDARD.encode(payload);
    format!(
        "{} cap toolchain-server catalog signature\n{}\n",
        COMMENT_PREFIX, b64
    )
}

/// Decode a 64-char hex ed25519 seed into a 32-byte array.
///
/// # Errors
/// Returns an error if the hex is malformed or not exactly 32 bytes.
pub fn seed_from_hex(hex_str: &str) -> anyhow::Result<[u8; 32]> {
    let bytes = hex::decode(hex_str.trim())?;
    anyhow::ensure!(
        bytes.len() == 32,
        "ed25519 seed must be 32 bytes, got {}",
        bytes.len()
    );
    let mut arr = [0u8; 32];
    arr.copy_from_slice(&bytes);
    Ok(arr)
}

/// Extract the base64 payload line from minisig file text (the line after
/// the comment line), trimmed.
///
/// # Errors
/// Returns an error if there is no non-empty payload line.
pub fn minisig_payload_b64(minisig_text: &str) -> anyhow::Result<String> {
    let mut lines = minisig_text.lines();
    let _comment = lines.next();
    let payload = lines.next().unwrap_or("").trim();
    anyhow::ensure!(!payload.is_empty(), "minisig has no base64 payload line");
    Ok(payload.to_string())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn signs_and_round_trips_key_id() {
        // A fixed seed; sign arbitrary catalog bytes.
        let seed = [0x42u8; 32];
        let catalog = b"catalog-version = 1\n";
        let minisig = sign_catalog_minisig(catalog, &seed);
        assert!(minisig.starts_with(COMMENT_PREFIX));
        let b64 = minisig_payload_b64(&minisig).unwrap();
        use base64::Engine as _;
        let payload = base64::engine::general_purpose::STANDARD.decode(b64.as_bytes()).unwrap();
        assert_eq!(payload.len(), 72, "signature(64) || key_id(8)");
        // key_id == SHA-512(public)[0:8] of the signing key.
        let signing_key = SigningKey::from_bytes(&seed);
        let public = signing_key.verifying_key().to_bytes();
        let expected_key_id = &Sha512::digest(public)[..8];
        assert_eq!(&payload[64..], expected_key_id);
        // The signature verifies over the catalog bytes.
        use ed25519_dalek::{Signature, Verifier, VerifyingKey};
        let sig = Signature::from_slice(&payload[..64]).unwrap();
        let vk = VerifyingKey::from_bytes(&public).unwrap();
        vk.verify(catalog, &sig).unwrap();
    }
}