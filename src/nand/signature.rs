//! Checks a ticket's signature with the certificates that the console keeps in `slc/rights/sys/cert.sys`.
//! MCP checks the whole chain up to its root key when a title starts. This finds a ticket that cannot
//! pass before anything is copied or compiled.

use crate::{sha1, sha256};

const RSA_4096_SHA1: u32 = 0x10000;
const RSA_2048_SHA1: u32 = 0x10001;
const RSA_4096_SHA256: u32 = 0x10003;
const RSA_2048_SHA256: u32 = 0x10004;
const SIGNATURE: usize = 4;
const RSA_2048_SIZE: usize = 0x100;
/// Where the signed part starts after an RSA-2048 signature. It starts with the issuer's name.
const TICKET_BODY: usize = 0x140;
const NAME_SIZE: usize = 0x40;

/// Whether the ticket's signature is right, or `None` when that cannot be told: another kind of
/// signature, or no certificate of its issuer.
pub(super) fn verify(ticket: &[u8], certificates: &[u8]) -> Option<bool> {
    let kind = be32(ticket, 0)?;
    let body = ticket.get(TICKET_BODY..)?;
    let hash = match kind {
        RSA_2048_SHA1 => sha1::digest(body).to_vec(),
        RSA_2048_SHA256 => sha256::digest(body).to_vec(),
        _ => return None,
    };
    let (modulus, exponent) = key_of(certificates, name(body, 0)?)?;
    let signature = ticket.get(SIGNATURE..SIGNATURE + RSA_2048_SIZE)?;
    Some(power(signature, exponent, modulus) == padded(&hash))
}

/// Whether the issuer with this key signed the data. `key` is the SHA-256 of its modulus and exponent, so the
/// certificates can come from anywhere.
pub(crate) fn signed_by(data: &[u8], certificates: &[u8], key: &[u8; 32]) -> bool {
    let issuer = data.get(TICKET_BODY..).and_then(|body| name(body, 0));
    let found = issuer.and_then(|issuer| key_of(certificates, issuer));
    found.is_some_and(|(modulus, exponent)| {
        sha256::digest(&[modulus, &exponent.to_be_bytes()].concat()) == *key
    }) && verify(data, certificates) == Some(true)
}

/// The RSA-2048 key of the certificate with this name, `<its issuer>-<its own name>`.
fn key_of<'a>(mut certificates: &'a [u8], wanted: &[u8]) -> Option<(&'a [u8], u32)> {
    loop {
        let body = match be32(certificates, 0)? {
            RSA_4096_SHA1 | RSA_4096_SHA256 => 0x240,
            RSA_2048_SHA1 | RSA_2048_SHA256 => 0x140,
            0x10002 | 0x10005 => 0x80,
            _ => return None,
        };
        let key = body + 0x88;
        let kind = be32(certificates, body + NAME_SIZE)?;
        let full = [
            name(certificates, body)?,
            b"-",
            name(certificates, body + NAME_SIZE + 4)?,
        ]
        .concat();
        if full == wanted {
            let modulus = certificates.get(key..key + RSA_2048_SIZE)?;
            let exponent = be32(certificates, key + RSA_2048_SIZE)?;
            // Anything else is no RSA key, so the file is damaged.
            let usable = kind == 1
                && modulus[0] & 0x80 != 0
                && modulus[RSA_2048_SIZE - 1] & 1 != 0
                && exponent & 1 != 0;
            return usable.then_some((modulus, exponent));
        }
        let size = match kind {
            0 => 0x238,
            1 => 0x138,
            2 => 0x78,
            _ => return None,
        };
        certificates = certificates.get(key + size..)?;
    }
}

fn be32(data: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_be_bytes(data.get(at..at + 4)?.try_into().ok()?))
}

fn name(data: &[u8], at: usize) -> Option<&[u8]> {
    data.get(at..at + NAME_SIZE)?.split(|&c| c == 0).next()
}

/// The hash as PKCS #1 v1.5 signs it.
fn padded(hash: &[u8]) -> Vec<u8> {
    let info: &[u8] = if hash.len() == 20 {
        b"\x30\x21\x30\x09\x06\x05\x2b\x0e\x03\x02\x1a\x05\x00\x04\x14"
    } else {
        b"\x30\x31\x30\x0d\x06\x09\x60\x86\x48\x01\x65\x03\x04\x02\x01\x05\x00\x04\x20"
    };
    let mut block = vec![0xFF; RSA_2048_SIZE];
    (block[0], block[1]) = (0, 1);
    let end = RSA_2048_SIZE - hash.len();
    block[end - info.len() - 1] = 0;
    block[end - info.len()..end].copy_from_slice(info);
    block[end..].copy_from_slice(hash);
    block
}

const LIMBS: usize = RSA_2048_SIZE / 4;
/// Little-endian limbs.
type Number = [u32; LIMBS];

/// `base ^ exponent mod modulus`, for a modulus whose highest bit is set.
fn power(base: &[u8], exponent: u32, modulus: &[u8]) -> Vec<u8> {
    let number = |bytes: &[u8]| -> Number {
        std::array::from_fn(|i| be32(bytes, RSA_2048_SIZE - 4 * (i + 1)).unwrap_or(0))
    };
    let modulus = number(modulus);
    let mut base = number(base);
    if !less(&base, &modulus) {
        subtract(&mut base, &modulus);
    }
    let mut result = [0; LIMBS];
    result[0] = 1;
    for bit in (0..32).rev() {
        result = multiply(&result, &result, &modulus);
        if exponent >> bit & 1 != 0 {
            result = multiply(&result, &base, &modulus);
        }
    }
    result
        .iter()
        .rev()
        .flat_map(|limb| limb.to_be_bytes())
        .collect()
}

fn less(a: &Number, b: &Number) -> bool {
    a.iter().rev().lt(b.iter().rev())
}

fn subtract(a: &mut Number, b: &Number) {
    let mut borrow = false;
    for (a, b) in a.iter_mut().zip(b) {
        let (value, first) = a.overflowing_sub(*b);
        let (value, second) = value.overflowing_sub(u32::from(borrow));
        *a = value;
        borrow = first || second;
    }
}

/// Doubles and adds. Both factors are below the modulus, and so is what it returns.
fn multiply(a: &Number, b: &Number, modulus: &Number) -> Number {
    let mut result = [0; LIMBS];
    let mut add = |term: Option<&Number>| {
        let mut carry = 0;
        for i in 0..LIMBS {
            let sum =
                u64::from(result[i]) + u64::from(term.map_or(result[i], |term| term[i])) + carry;
            result[i] = sum as u32;
            carry = sum >> 32;
        }
        if carry != 0 || !less(&result, modulus) {
            subtract(&mut result, modulus);
        }
    };
    for bit in (0..LIMBS * 32).rev() {
        add(None);
        if b[bit / 32] >> (bit % 32) & 1 != 0 {
            add(Some(a));
        }
    }
    result
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    // Made for this test with `openssl genrsa` and `openssl dgst -sign`.
    const MODULUS: &str = "b108db218f5ee2b655998d995fd379074406fbfe187009d48b27fdc3acc8c12ca58bf3f250ed6f1512ece6d4\
         37c2f125c6d74716b2f52fcedb0fec7c7fc9bdf1ef358291655f032fb75e1d438760632d59d046516d5ea65d\
         e457622fa33b3cff98a3d755612a227ac97189bb80afc963a44a8f26141dbcbf0f126dcdfd81c73b89f966f1\
         c1f0ee37c82e975f6fcef6db1cffb3d69ef896590fd8797a731b0abacb5de9eed72be41760640a67b1bd6aca\
         9d1b8234aa63ac46531aea8d939e336050feb37777cc319f046772b2dcb686a169a3eed4899fc0106ddce6cc\
         8894c057e1666f7a40deed06468457fd4b4ec40b15239b0c6584803ec7e0fa2c9a2949c7";
    const MESSAGE: &[u8] = b"signed by a test key";
    const WITH_SHA256: &str = "a5fc185b0912be54f7bafc2007d52f476c7ceb1a99c299e4070bdf5358318ddfcd90aabe32ce27e8f1dcf402\
         2c6dc367f545429292a3e6ec41f2f9a55820aab807fb53c65cbfd1cf40f59346a5804437ccf9decd9a5a2b99\
         1f6d3d70a52d44e29606c660c1c45aff17288ab6dab33888cd944c9517b61ee921d93a3c3f135c1ed0c0cec8\
         76529680c9232cec6d3b90b4f3d8a30769847daf1a23929f3277e7c196fe3a759379146fbbd8f84ffbf2e4f1\
         f015b63528b1e9aa8634e3744123c330920fec6cd7c4481065de407decbf59f1205862aa6b0168f43b65f585\
         3dac9caf56289f78b89c0d084f0b840c8678e214dc598ae11eeee701839f8af079408f17";
    const WITH_SHA1: &str = "8e14aaae09d38c419e02f2ca73a03b449da28140d59e356fce1e980c9baa605ac98866dbba39e1b58a0d5bf4\
         bea0cb0a94d45e0a7ef474b912a5b15b90cb3e64a4a312d70fc2f1b81bc8bee74bd980d8674a6e8a80a89f2b\
         c7b7b481c4320c280769572b4bc18f4b4fcdd6279e6af513ea7f5c0c125ad771f2cfec22f71eb6eb5ed226d3\
         79f3f6a50efec9ff414cf57c7c5e2ff0d554d4b6da3532cfec11b665fbb9e6b94065abf531e63586427d061d\
         54a31f99eaac01ae9f5078c325e0eab8706781ed6bfb763ccebef4caca6ad79a4c5d9986733c8a9d044d11f3\
         f16bb03197d0d19867facae17615c7cb3fc6f86b43558400a2610dedc5fc513ea785fc29";

    fn unhex(text: &str) -> Vec<u8> {
        let digits = text.as_bytes().chunks(2);
        digits
            .map(|pair| u8::from_str_radix(std::str::from_utf8(pair).unwrap(), 16).unwrap())
            .collect()
    }

    /// A certificate `Root-CA-<name>` for a key with the exponent 1, whose signatures are the padded hash itself.
    pub fn certificate(name: &str) -> Vec<u8> {
        let mut data = vec![0; 0x140 + 0x88 + 0x138];
        data[..4].copy_from_slice(&RSA_2048_SHA256.to_be_bytes());
        data[0x140..0x147].copy_from_slice(b"Root-CA");
        data[0x180..0x184].copy_from_slice(&1u32.to_be_bytes());
        data[0x184..0x184 + name.len()].copy_from_slice(name.as_bytes());
        data[0x1C8..0x2C8].fill(0xFF);
        data[0x2C8..0x2CC].copy_from_slice(&1u32.to_be_bytes());
        data
    }

    /// Signs a ticket for that certificate.
    pub fn sign(ticket: &mut [u8], name: &str) {
        let issuer = format!("Root-CA-{name}");
        ticket[..4].copy_from_slice(&RSA_2048_SHA256.to_be_bytes());
        ticket[TICKET_BODY..TICKET_BODY + issuer.len()].copy_from_slice(issuer.as_bytes());
        let block = padded(&sha256::digest(&ticket[TICKET_BODY..]));
        ticket[SIGNATURE..SIGNATURE + RSA_2048_SIZE].copy_from_slice(&block);
    }

    #[test]
    fn signatures_made_by_openssl_are_right() {
        let modulus = unhex(MODULUS);
        for (signature, hash) in [
            (WITH_SHA256, sha256::digest(MESSAGE).to_vec()),
            (WITH_SHA1, sha1::digest(MESSAGE).to_vec()),
        ] {
            let mut signature = unhex(signature);
            assert_eq!(power(&signature, 0x10001, &modulus), padded(&hash));
            signature[100] ^= 1;
            assert_ne!(power(&signature, 0x10001, &modulus), padded(&hash));
        }
    }

    #[test]
    fn a_ticket_is_checked_with_its_issuers_certificate() {
        let certificates = [certificate("CP"), certificate("XS")].concat();
        let mut ticket = vec![7; 0x350];
        ticket[TICKET_BODY..TICKET_BODY + NAME_SIZE].fill(0);
        sign(&mut ticket, "XS");
        assert_eq!(verify(&ticket, &certificates), Some(true));
        ticket[0x1DC] ^= 1;
        assert_eq!(verify(&ticket, &certificates), Some(false));
        // Nothing to check it with, or nothing that can be checked.
        assert_eq!(verify(&ticket, &certificate("CP")), None);
        assert_eq!(verify(&ticket, &[]), None);
        assert_eq!(verify(&ticket, &certificates[..0x400]), None);
        let mut damaged = certificate("XS");
        damaged[0x2C8..0x2CC].fill(0);
        assert_eq!(verify(&ticket, &damaged), None);
        ticket[3] = 2;
        assert_eq!(verify(&ticket, &certificates), None);
        assert_eq!(verify(&[], &certificates), None);
    }
}
