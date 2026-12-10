//! Validation CLI (temporary, until the server proper lands): signs a
//! catalog with an ed25519 seed and, given an existing minisig file, checks
//! the Rust signature reproduces it byte-for-byte. This proves the server's
//! signing matches the openssl/cap-accepted minisig format.
//!
//! usage: toolchain-server <catalog.toml> <seed-hex> [existing.minisig]

use std::fs;

fn main() -> anyhow::Result<()> {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        eprintln!("usage: toolchain-server <catalog.toml> <seed-hex> [existing.minisig]");
        std::process::exit(2);
    }
    let catalog = fs::read(&args[1])?;
    let seed = toolchain_server::seed_from_hex(&args[2])?;
    let minisig = toolchain_server::sign_catalog_minisig(&catalog, &seed);

    if args.len() > 3 {
        let existing = fs::read_to_string(&args[3])?;
        let existing_b64 = toolchain_server::minisig_payload_b64(&existing)?;
        let mine_b64 = toolchain_server::minisig_payload_b64(&minisig)?;
        if existing_b64 == mine_b64 {
            println!(
                "MATCH: Rust ed25519 signing reproduces the existing minisig \
                 payload (sig||key_id) byte-for-byte"
            );
        } else {
            println!("MISMATCH:");
            println!("  existing: {existing_b64}");
            println!("  mine:     {mine_b64}");
            std::process::exit(1);
        }
    } else {
        print!("{minisig}");
    }
    Ok(())
}