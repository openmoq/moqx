// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The worker's rustls server config: aws-lc-rs, the certificate chain and key from PEM, and the
//! moqt ALPN list in moqx's preference order.

use std::sync::Arc;

use rustls::pki_types::CertificateDer;
use rustls::pki_types::PrivateKeyDer;
use rustls::pki_types::pem::PemObject;

use crate::settings::Settings;
use crate::settings::SettingsError;

/// Builds the TLS 1.3 server config of `settings`.
pub fn server_config(settings: &Settings) -> Result<Arc<rustls::ServerConfig>, SettingsError> {
    let chain = CertificateDer::pem_slice_iter(&settings.cert_chain_pem)
        .collect::<Result<Vec<_>, _>>()
        .map_err(|error| SettingsError::Invalid(format!("certificate chain: {error}")))?;
    if chain.is_empty() {
        return Err(SettingsError::Invalid(
            "certificate chain: no certificate".to_owned(),
        ));
    }
    let key = PrivateKeyDer::from_pem_slice(&settings.private_key_pem)
        .map_err(|error| SettingsError::Invalid(format!("private key: {error}")))?;
    let alpn: Vec<&[u8]> = settings.alpn.iter().map(Vec::as_slice).collect();
    let config = mvfstr_tls::server_config(
        rustls::crypto::aws_lc_rs::default_provider(),
        Arc::new(rustls::time_provider::DefaultTimeProvider),
        chain,
        key,
        &alpn,
    )
    .map_err(|error| SettingsError::Invalid(format!("TLS: {error}")))?;
    Ok(Arc::new(config))
}
