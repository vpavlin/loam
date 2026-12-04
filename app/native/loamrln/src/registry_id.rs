//! Hex helpers, from logos-co/logos-rln-modules d9f8b3d rust-lib/src/registry_id.rs (MIT OR Apache-2.0).
pub(crate) fn bytes_to_hex(data: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(data.len() * 2);
    for b in data {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0xf) as usize] as char);
    }
    out
}

/// Whitespace-trimming, 0x/0X-tolerant hex decoder. Even length required.
pub(crate) fn hex_to_vec(hex: &str) -> Option<Vec<u8>> {
    let s = hex.trim();
    let s = s
        .strip_prefix("0x")
        .or_else(|| s.strip_prefix("0X"))
        .unwrap_or(s);
    if !s.len().is_multiple_of(2) {
        return None;
    }
    let bytes = s.as_bytes();
    let mut out = Vec::with_capacity(bytes.len() / 2);
    for pair in bytes.chunks(2) {
        let hi = (pair[0] as char).to_digit(16)?;
        let lo = (pair[1] as char).to_digit(16)?;
        out.push(((hi << 4) | lo) as u8);
    }
    Some(out)
}

/// Exactly 32 bytes or None.
pub(crate) fn hex_to_bytes32(hex: &str) -> Option<[u8; 32]> {
    let v = hex_to_vec(hex)?;
    v.try_into().ok()
}
