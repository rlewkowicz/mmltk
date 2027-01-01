//! One private CA per user. Only the public DER certificate leaves this module.
//! A short-lived server key and IP certificate live in memory for each session.
use super::Error;
use openssl::asn1::Asn1Time;
use openssl::bn::{BigNum, MsbOption};
use openssl::ec::{EcGroup, EcKey};
use openssl::hash::MessageDigest;
use openssl::nid::Nid;
use openssl::pkey::{PKey, Private};
use openssl::ssl::{SslAcceptor, SslMethod};
use openssl::x509::extension::{
    AuthorityKeyIdentifier, BasicConstraints, ExtendedKeyUsage, KeyUsage, SubjectAlternativeName,
    SubjectKeyIdentifier,
};
use openssl::x509::{X509, X509Name};
use std::fs::{self, DirBuilder, OpenOptions};
use std::io::{ErrorKind, Read, Write};
use std::net::Ipv4Addr;
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt};
use std::path::Path;
use std::time::{SystemTime, UNIX_EPOCH};

/// Pairs a Phone certificate with its corresponding private signing key.
struct Identity {
    /// X.509 identity for the local authority or HTTPS server.
    cert: X509,
    /// Private key corresponding to this certificate’s public key.
    key: PKey<Private>,
}

/// Issues a local authority valid for 3,650 days or an in-memory 90-day server identity for a
/// nonempty IPv4 address list.
fn issue(issuer: Option<(&Identity, &[Ipv4Addr])>) -> Result<Identity, Error> {
    let group = EcGroup::from_curve_name(Nid::X9_62_PRIME256V1)?;
    let key = PKey::from_ec_key(EcKey::generate(&group)?)?;
    let mut serial = BigNum::new()?;
    serial.rand(128, MsbOption::ONE, false)?;
    let mut name = X509Name::builder()?;
    let subject = match issuer {
        Some((_, ips)) => ips.first().ok_or("Missing Phone address")?.to_string(),
        None => format!("MMLTK Phone {}", &serial.to_hex_str()?[..8]),
    };
    name.append_entry_by_text("CN", &subject)?;
    let name = name.build();
    let mut cert = X509::builder()?;
    cert.set_version(2)?;
    cert.set_serial_number(serial.to_asn1_integer()?.as_ref())?;
    cert.set_subject_name(&name)?;
    cert.set_pubkey(&key)?;
    let now = SystemTime::now().duration_since(UNIX_EPOCH)?.as_secs() as i64;
    cert.set_not_before(Asn1Time::from_unix(now - 3600)?.as_ref())?;
    cert.set_not_after(
        Asn1Time::days_from_now(if issuer.is_some() { 90 } else { 3650 })?.as_ref(),
    )?;
    let id = SubjectKeyIdentifier::new().build(&cert.x509v3_context(None, None))?;
    cert.append_extension(id)?;
    let signer = if let Some((ca, ips)) = issuer {
        cert.set_issuer_name(ca.cert.subject_name())?;
        cert.append_extension(BasicConstraints::new().critical().build()?)?;
        cert.append_extension(KeyUsage::new().critical().digital_signature().build()?)?;
        cert.append_extension(ExtendedKeyUsage::new().server_auth().build()?)?;
        let context = cert.x509v3_context(Some(&ca.cert), None);
        let mut san = SubjectAlternativeName::new();
        for ip in ips {
            san.ip(&ip.to_string());
        }
        let san = san.build(&context)?;
        let issuer_id = AuthorityKeyIdentifier::new().keyid(true).build(&context)?;
        cert.append_extension(san)?;
        cert.append_extension(issuer_id)?;
        &ca.key
    } else {
        cert.set_issuer_name(&name)?;
        cert.append_extension(BasicConstraints::new().critical().ca().pathlen(0).build()?)?;
        cert.append_extension(
            KeyUsage::new()
                .critical()
                .key_cert_sign()
                .crl_sign()
                .build()?,
        )?;
        &key
    };
    cert.sign(signer, MessageDigest::sha256())?;
    Ok(Identity {
        cert: cert.build(),
        key,
    })
}

/// Takes a nonblocking directory lock and atomically replaces a missing or expired local authority,
/// rejecting unsafe permissions or invalid key pairs.
fn authority(dir: &Path) -> Result<Identity, Error> {
    DirBuilder::new().recursive(true).mode(0o700).create(dir)?;
    let directory = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
        .open(dir)?;
    let meta = directory.metadata()?;
    // SAFETY: geteuid takes no arguments and has no error conditions.
    let uid = unsafe { libc::geteuid() };
    if meta.uid() != uid || meta.mode() & 0o022 != 0 {
        return Err("Phone data directory must be writable only by your account".into());
    }
    directory.try_lock()?;
    let path = dir.join("authority.pem");
    match OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW)
        .open(&path)
    {
        Ok(mut file) => {
            let meta = file.metadata()?;
            if !meta.is_file() || meta.uid() != uid || meta.mode() & 0o077 != 0 {
                return Err("Phone certificate file must be private to your account".into());
            }
            let mut pem = Vec::new();
            file.read_to_end(&mut pem)?;
            let cert = X509::from_pem(&pem)?;
            let key = PKey::private_key_from_pem(&pem)?;
            if !cert.public_key()?.public_eq(&key) || !cert.verify(&key)? {
                return Err("Invalid Phone certificate authority".into());
            }
            if cert.not_after() > Asn1Time::days_from_now(0)?.as_ref() {
                return Ok(Identity { cert, key });
            }
        }
        Err(e) if e.kind() == ErrorKind::NotFound => (),
        Err(e) => return Err(e.into()),
    }
    let ca = issue(None)?;
    // Publish the whole identity atomically so a crash cannot split cert and key.
    let tmp = dir.join(format!(
        ".{}.tmp",
        ca.cert.serial_number().to_bn()?.to_hex_str()?
    ));
    let mut file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o600)
        .custom_flags(libc::O_NOFOLLOW)
        .open(&tmp)?;
    file.write_all(&ca.cert.to_pem()?)?;
    file.write_all(&ca.key.private_key_to_pem_pkcs8()?)?;
    file.sync_all()?;
    fs::rename(tmp, path)?;
    Ok(ca)
}

/// Build the TLS acceptor for the supplied addresses and return the public authority certificate in
/// DER form.
pub(super) fn for_addresses(dir: &Path, ips: &[Ipv4Addr]) -> Result<(SslAcceptor, Vec<u8>), Error> {
    let ca = authority(dir).map_err(|e| format!("Could not prepare Phone certificates: {e}"))?;
    let server = issue(Some((&ca, ips)))?;
    let mut tls = SslAcceptor::mozilla_intermediate_v5(SslMethod::tls_server())?;
    tls.set_certificate(&server.cert)?;
    tls.set_private_key(&server.key)?;
    tls.check_private_key()?;
    Ok((tls.build(), ca.cert.to_der()?))
}
