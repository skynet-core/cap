//! cap toolchain-server: HTTPS toolchain-archive server.
//!
//! v1 serves a storage directory of toolchain archives (catalog.toml,
//! catalog.toml.minisig and the `.tar.zst` bundles) over HTTPS with
//! server-authenticated TLS (ring backend). mTLS-authenticated uploads and
//! server-side ed25519 catalog signing are layered on top next.
//!
//! Configuration is via environment (all optional, with dev defaults):
//!   TOOLCHAIN_STORAGE      archive directory to serve   (default ./storage)
//!   TOOLCHAIN_SERVER_CERT  TLS cert PEM                 (pki/certs/server.crt)
//!   TOOLCHAIN_SERVER_KEY   TLS key PEM                  (pki/certs/server.key)
//!   TOOLCHAIN_LISTEN       bind address                 (127.0.0.1:8443)

use axum::Router;
use axum_server::tls_rustls::RustlsConfig;
use std::net::SocketAddr;
use std::path::PathBuf;
use tower_http::services::ServeDir;

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    let storage = PathBuf::from(
        std::env::var("TOOLCHAIN_STORAGE").unwrap_or_else(|_| "storage".into()),
    );
    let cert = std::env::var("TOOLCHAIN_SERVER_CERT")
        .unwrap_or_else(|_| "pki/certs/server.crt".into());
    let key = std::env::var("TOOLCHAIN_SERVER_KEY")
        .unwrap_or_else(|_| "pki/certs/server.key".into());
    let listen: SocketAddr = std::env::var("TOOLCHAIN_LISTEN")
        .unwrap_or_else(|_| "127.0.0.1:8443".into())
        .parse()?;

    if !storage.is_dir() {
        anyhow::bail!(
            "TOOLCHAIN_STORAGE is not a directory: {}",
            storage.display()
        );
    }

    // Serve the archive directory: catalog.toml, catalog.toml.minisig and
    // the bundle .tar.zst files. ServeDir streams (bundles are large),
    // handles path-traversal safety, content types and range requests.
    let app = Router::new().fallback_service(ServeDir::new(&storage));

    let tls = RustlsConfig::from_pem_file(&cert, &key).await?;
    eprintln!(
        "toolchain-server: serving {} at https://{}",
        storage.display(),
        listen
    );
    axum_server::bind_rustls(listen, tls)
        .serve(app.into_make_service())
        .await?;
    Ok(())
}