//! cap toolchain-server: HTTPS toolchain-archive server.
//!
//! Two listeners:
//!   - **serving** (public, server-auth TLS): GET the archive directory
//!     (catalog.toml, catalog.toml.minisig, bundles), streamed.
//!   - **upload** (mTLS, client cert mandatory): POST /upload accepts a
//!     multipart `catalog` (catalog.toml text) + `bundle` (the .tar.zst,
//!     streamed to disk), signs the catalog with the server's ed25519 key
//!     (cap.toolchain-server's minisig format) and stores all three.
//!
//! mTLS is enforced at the TLS layer (WebPkiClientVerifier requires a client
//! cert signed by the client CA), so untrusted clients fail the handshake and
//! the upload handler needs no peer-cert extraction. Serving stays public so
//! cap can download and validate archives by signature alone.
//!
//! Config (env, with dev defaults):
//!   TOOLCHAIN_STORAGE        archive dir            (./storage)
//!   TOOLCHAIN_SERVER_CERT    TLS cert PEM           (pki/certs/server.crt)
//!   TOOLCHAIN_SERVER_KEY     TLS key PEM            (pki/certs/server.key)
//!   TOOLCHAIN_CLIENT_CA      mTLS client CA PEM     (pki/certs/ca.crt)
//!   TOOLCHAIN_SIGNING_KEY    ed25519 sign key PEM   (pki/certs/signing.pem)
//!   TOOLCHAIN_LISTEN         serving bind address   (127.0.0.1:8443)
//!   TOOLCHAIN_UPLOAD_LISTEN  upload bind address    (127.0.0.1:8444)

use axum::extract::Multipart;
use axum::http::StatusCode;
use axum::response::IntoResponse;
use axum::routing::post;
use axum::{Router, extract::State};
use axum_server::tls_rustls::RustlsConfig;
use futures_util::StreamExt as _;
use rustls::pki_types::{CertificateDer, PrivateKeyDer, PrivatePkcs8KeyDer};
use rustls::server::{ServerConfig, WebPkiClientVerifier};
use rustls::RootCertStore;
use std::net::SocketAddr;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use tokio::io::AsyncWriteExt as _;
use tower_http::services::ServeDir;

/// Shared state for the upload handler.
struct AppState {
    storage: PathBuf,
    signing_seed: [u8; 32],
}

/// Load a 32-byte ed25519 signing seed from a PKCS#8 PEM key file. The seed
/// is the trailing 32 bytes of the PKCS#8 PrivateKeyInfo DER (RFC 8410) —
/// the same extraction as the openssl `tail -c 32` in make-m0-bundle.sh, so
/// the server signs exactly as the dev pipeline does.
///
/// # Errors
/// Returns an error if the file is unreadable, holds no PKCS#8 key, or the
/// key is too short.
/// Decode a PKCS#8 "PRIVATE KEY" PEM (the base64 body between the BEGIN/END
/// markers) to its DER bytes.
fn decode_pkcs8_pem(pem: &str) -> anyhow::Result<Vec<u8>> {
    use base64::Engine as _;
    let mut b64 = String::new();
    let mut in_block = false;
    for line in pem.lines() {
        let t = line.trim();
        if t.starts_with("-----BEGIN") {
            in_block = true;
            continue;
        }
        if t.starts_with("-----END") {
            break;
        }
        if in_block {
            b64.push_str(t);
        }
    }
    anyhow::ensure!(!b64.is_empty(), "no PEM private-key body found");
    Ok(base64::engine::general_purpose::STANDARD.decode(b64)?)
}

/// Load a 32-byte ed25519 signing seed from a PKCS#8 PEM key file. The seed
/// is the trailing 32 bytes of the PKCS#8 PrivateKeyInfo DER (RFC 8410) —
/// the same `tail -c 32` extraction make-m0-bundle.sh uses, so the server
/// signs exactly as the dev pipeline does.
///
/// # Errors
/// Returns an error if the file is unreadable, has no PEM body, or the DER
/// is too short.
fn load_signing_seed(pem_path: &Path) -> anyhow::Result<[u8; 32]> {
    let pem = std::fs::read_to_string(pem_path)?;
    let der = decode_pkcs8_pem(&pem)?;
    anyhow::ensure!(
        der.len() >= 32,
        "PKCS#8 DER too short for an ed25519 seed: {}",
        pem_path.display()
    );
    let mut seed = [0u8; 32];
    seed.copy_from_slice(&der[der.len() - 32..]);
    Ok(seed)
}

/// Read every PEM certificate in a buffer.
fn read_certs(pem: &[u8]) -> anyhow::Result<Vec<CertificateDer<'static>>> {
    let mut reader = std::io::BufReader::new(pem);
    let mut out = Vec::new();
    for c in rustls_pemfile::certs(&mut reader) {
        out.push(c?);
    }
    anyhow::ensure!(!out.is_empty(), "no certificates found in PEM");
    Ok(out)
}

/// Build a rustls server config that REQUIRES a client certificate (mTLS),
/// verified against the client CA. Server cert/key are the same as serving.
///
/// # Errors
/// Returns an error if the cert/key/CA files are unreadable or malformed.
fn build_mtls_config(
    cert_path: &Path,
    key_path: &Path,
    ca_path: &Path,
) -> anyhow::Result<Arc<ServerConfig>> {
    let certs = read_certs(&std::fs::read(cert_path)?)?;

    let key_pem = std::fs::read_to_string(key_path)?;
    let key_der = decode_pkcs8_pem(&key_pem)?;
    let key = PrivateKeyDer::Pkcs8(PrivatePkcs8KeyDer::from(key_der));

    let mut roots = RootCertStore::empty();
    for c in read_certs(&std::fs::read(ca_path)?)? {
        roots.add(c)?;
    }
    let verifier = WebPkiClientVerifier::builder(Arc::new(roots)).build()?;
    let config = ServerConfig::builder()
        .with_client_cert_verifier(verifier)
        .with_single_cert(certs, key)?;
    Ok(Arc::new(config))
}

/// Validate an uploaded bundle filename: a bare, safe `.tar.zst` name (no
/// path separators or traversal).
fn safe_bundle_name(name: &str) -> anyhow::Result<String> {
    anyhow::ensure!(
        !name.is_empty() && !name.contains('/') && !name.contains('\\') && !name.contains(".."),
        "unsafe bundle filename: {name}"
    );
    anyhow::ensure!(
        name.ends_with(".tar.zst"),
        "bundle must be a .tar.zst archive: {name}"
    );
    Ok(name.to_string())
}

/// Map an error to a 400 response body.
fn req_err(e: impl std::fmt::Display) -> (StatusCode, String) {
    (StatusCode::BAD_REQUEST, e.to_string())
}

/// Map an error to a 500 response body.
fn io_err(e: impl std::fmt::Display) -> (StatusCode, String) {
    (StatusCode::INTERNAL_SERVER_ERROR, e.to_string())
}

/// mTLS upload handler: accept a multipart `catalog` (catalog.toml text) +
/// `bundle` (the .tar.zst, streamed to disk), sign the catalog with the
/// server's ed25519 key, and store catalog.toml + catalog.toml.minisig +
/// the bundle.
async fn upload(
    State(state): State<Arc<AppState>>,
    mut multipart: Multipart,
) -> Result<impl IntoResponse, (StatusCode, String)> {
    let mut catalog: Option<String> = None;
    let mut stored_bundle: Option<String> = None;
    while let Some(mut field) = multipart.next_field().await.map_err(req_err)? {
        let name = field.name().unwrap_or_default().to_string();
        match name.as_str() {
            "catalog" => {
                catalog = Some(field.text().await.map_err(req_err)?);
            }
            "bundle" => {
                let raw = field.file_name().unwrap_or("bundle.tar.zst").to_string();
                let fname = safe_bundle_name(&raw).map_err(req_err)?;
                let path = state.storage.join(&fname);
                let mut file =
                    tokio::fs::File::create(&path).await.map_err(io_err)?;
                while let Some(chunk) = field.next().await {
                    let chunk = chunk.map_err(req_err)?;
                    file.write_all(&chunk).await.map_err(io_err)?;
                }
                file.flush().await.map_err(io_err)?;
                stored_bundle = Some(fname);
            }
            _ => {} // ignore unknown fields
        }
    }
    let catalog =
        catalog.ok_or((StatusCode::BAD_REQUEST, "missing 'catalog' field".to_string()))?;
    let bundle = stored_bundle
        .ok_or((StatusCode::BAD_REQUEST, "missing 'bundle' field".to_string()))?;

    // Sign the catalog with the server's ed25519 key (cap-verified format).
    let minisig =
        toolchain_server::sign_catalog_minisig(catalog.as_bytes(), &state.signing_seed);
    tokio::fs::write(state.storage.join("catalog.toml"), catalog.as_bytes())
        .await
        .map_err(io_err)?;
    tokio::fs::write(state.storage.join("catalog.toml.minisig"), minisig.as_bytes())
        .await
        .map_err(io_err)?;

    Ok((
        StatusCode::OK,
        format!("stored bundle {bundle}; signed catalog.toml with the server key\n"),
    ))
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    let storage = PathBuf::from(
        std::env::var("TOOLCHAIN_STORAGE").unwrap_or_else(|_| "storage".into()),
    );
    let cert = PathBuf::from(
        std::env::var("TOOLCHAIN_SERVER_CERT").unwrap_or_else(|_| "pki/certs/server.crt".into()),
    );
    let key = PathBuf::from(
        std::env::var("TOOLCHAIN_SERVER_KEY").unwrap_or_else(|_| "pki/certs/server.key".into()),
    );
    let ca = PathBuf::from(
        std::env::var("TOOLCHAIN_CLIENT_CA").unwrap_or_else(|_| "pki/certs/ca.crt".into()),
    );
    let signing_key = PathBuf::from(
        std::env::var("TOOLCHAIN_SIGNING_KEY").unwrap_or_else(|_| "pki/certs/signing.pem".into()),
    );
    let serve_addr: SocketAddr = std::env::var("TOOLCHAIN_LISTEN")
        .unwrap_or_else(|_| "127.0.0.1:8443".into())
        .parse()?;
    let upload_addr: SocketAddr = std::env::var("TOOLCHAIN_UPLOAD_LISTEN")
        .unwrap_or_else(|_| "127.0.0.1:8444".into())
        .parse()?;

    if !storage.is_dir() {
        anyhow::bail!(
            "TOOLCHAIN_STORAGE is not a directory: {}",
            storage.display()
        );
    }
    let signing_seed = load_signing_seed(&signing_key)?;
    let state = Arc::new(AppState {
        storage: storage.clone(),
        signing_seed,
    });

    // Public serving listener (server-auth TLS; GET archives, streamed).
    let serve_app = Router::new().fallback_service(ServeDir::new(&storage));
    let serve_tls = RustlsConfig::from_pem_file(&cert, &key).await?;

    // mTLS upload listener (client cert mandatory; POST /upload signs+stores).
    // Toolchain bundles are hundreds of MB, so the request-body limit is
    // lifted for this route; uploaders are trusted (client cert required).
    let upload_app = Router::new()
        .route("/upload", post(upload))
        .layer(axum::extract::DefaultBodyLimit::disable())
        .with_state(state);
    let upload_tls = RustlsConfig::from_config(build_mtls_config(&cert, &key, &ca)?);

    eprintln!(
        "toolchain-server: serving {} at https://{}; mTLS upload at https://{}/upload",
        storage.display(),
        serve_addr,
        upload_addr
    );
    let serving = axum_server::bind_rustls(serve_addr, serve_tls)
        .serve(serve_app.into_make_service());
    let uploading = axum_server::bind_rustls(upload_addr, upload_tls)
        .serve(upload_app.into_make_service());
    tokio::try_join!(serving, uploading)?;
    Ok(())
}