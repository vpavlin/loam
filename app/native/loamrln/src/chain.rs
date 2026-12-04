//! The phone's membership, read from the LEZ chain (loam-transport ADR 0025).
//!
//! A phone has no rln_module. Once a hub had its commitment registered (the network's allocator pays),
//! the phone reads what a proof needs straight from the registry's accounts, the way
//! logos-rln-lez-module does: its membership account (rate limit, validity) and the tree's main
//! account (leaf, Merkle path, the roots a validator accepts). The app fetches the accounts over the
//! sequencer's JSON-RPC (`getAccount`); this file only derives account ids and decodes bytes.
//!
//! Layouts and seeds follow logos-co/logos-lez-rln `rln-layouts` (ef874a4, MIT OR Apache-2.0):
//! `state.rs` (ConfigState 160 B, MembershipState 56 B), `spel_pda.rs` (seeds), `sparse.rs` (tree
//! nodes) and `lib.rs` (TreeMainLayout offsets); the PDA hash is logos-rln-lez-module `rln_core.rs`.

use rln::prelude::{CanonicalDeserialize, CanonicalSerialize, Fr, Hasher, PoseidonHash};
use serde_json::{json, Map, Value};
use sha2::{Digest, Sha256};

use crate::registry_id::{bytes_to_hex, hex_to_bytes32};

pub(crate) const TREE_DEPTH: usize = 9;
const ROOT_HISTORY_SIZE: usize = 4;
const OFFSET_DEPTH: usize = 0;
const OFFSET_NEXT_INDEX: usize = 1;
const OFFSET_ROOT: usize = 9;
const OFFSET_ROOT_HISTORY: usize = 41;
const OFFSET_CACHED_NODES: usize = OFFSET_ROOT_HISTORY + ROOT_HISTORY_SIZE * 32;
const OFFSET_TREE_DATA: usize = OFFSET_CACHED_NODES + (TREE_DEPTH + 1) * 32;
const CONFIG_STATE_SIZE: usize = 160;
const MEMBERSHIP_STATE_SIZE: usize = 56;
const PDA_PREFIX: &[u8; 32] = b"/LEE/v0.2/AccountId/PDA/\x00\x00\x00\x00\x00\x00\x00\x00";
const NATIVE_TOKEN_PROGRAM: [u8; 32] = [0u8; 32];

// ---- base58 (account ids on the wire) -----------------------------------------------------------

const B58: &[u8; 58] = b"123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

pub(crate) fn b58_encode(bytes: &[u8]) -> String {
    let mut digits: Vec<u8> = Vec::new(); // base-58 digits, little-endian
    for &b in bytes {
        let mut carry = b as u32;
        for d in digits.iter_mut() {
            carry += (*d as u32) << 8;
            *d = (carry % 58) as u8;
            carry /= 58;
        }
        while carry > 0 { digits.push((carry % 58) as u8); carry /= 58; }
    }
    let zeros = bytes.iter().take_while(|&&b| b == 0).count();
    let mut s = String::with_capacity(zeros + digits.len());
    for _ in 0..zeros { s.push('1'); }
    for &d in digits.iter().rev() { s.push(B58[d as usize] as char); }
    s
}

pub(crate) fn b58_decode32(s: &str) -> Option<[u8; 32]> {
    let mut bytes: Vec<u8> = Vec::new(); // little-endian
    for c in s.bytes() {
        let mut carry = B58.iter().position(|&x| x == c)? as u32;
        for b in bytes.iter_mut() {
            carry += (*b as u32) * 58;
            *b = (carry & 0xff) as u8;
            carry >>= 8;
        }
        while carry > 0 { bytes.push((carry & 0xff) as u8); carry >>= 8; }
    }
    let zeros = s.bytes().take_while(|&c| c == b'1').count();
    let mut out = vec![0u8; zeros];
    out.extend(bytes.iter().rev());
    out.try_into().ok()
}

// ---- ids --------------------------------------------------------------------------------------

fn label_seed(label: &str) -> [u8; 32] {
    let mut out = [0u8; 32];
    out[..label.len()].copy_from_slice(label.as_bytes());
    out
}
fn combine_seeds(seeds: &[&[u8; 32]]) -> [u8; 32] {
    let mut h = Sha256::new();
    for s in seeds { h.update(s); }
    h.finalize().into()
}
fn derive_pda(program: &[u8; 32], seed: &[u8; 32]) -> [u8; 32] {
    let mut h = Sha256::new();
    h.update(PDA_PREFIX);
    h.update(program);
    h.update(seed);
    h.finalize().into()
}

// ---- getAccount's data.actor_states: {"<program b58>": [bytes…]} ------------------------------------

fn shards(states: &Value) -> Result<Vec<([u8; 32], Vec<u8>)>, String> {
    let Some(obj) = states.as_object() else { return Ok(Vec::new()) }; // null = no such account
    let mut out = Vec::new();
    for (program, bytes) in obj {
        let p = b58_decode32(program).ok_or_else(|| format!("actor_states: bad program id {program}"))?;
        let data: Vec<u8> = match bytes {
            Value::Array(a) => a.iter().map(|v| v.as_u64().map(|x| x as u8).ok_or("actor_states: not a byte")).collect::<Result<_, _>>()?,
            Value::String(h) => crate::registry_id::hex_to_vec(h).ok_or("actor_states: bad hex")?,
            _ => return Err("actor_states: expected a byte array".into()),
        };
        out.push((p, data));
    }
    Ok(out)
}
fn shard_of(states: &Value, program: &[u8; 32]) -> Result<Option<Vec<u8>>, String> {
    Ok(shards(states)?.into_iter().find(|(p, d)| p == program && !d.is_empty()).map(|(_, d)| d))
}
fn u32_at(d: &[u8], o: usize) -> u32 { u32::from_le_bytes(d[o..o + 4].try_into().unwrap()) }
fn u64_at(d: &[u8], o: usize) -> u64 { u64::from_le_bytes(d[o..o + 8].try_into().unwrap()) }
fn b32_at(d: &[u8], o: usize) -> [u8; 32] { d[o..o + 32].try_into().unwrap() }

/// Step 1: from the config account's actor_states and the phone's commitment, the two accounts to read
/// next and the registry's rules. Request {"config_states":{…},"commitment":hex}.
pub(crate) fn accounts(req: &Value) -> Result<Value, String> {
    let commitment = hex_to_bytes32(req["commitment"].as_str().unwrap_or("")).ok_or("commitment: expected 32-byte hex")?;
    let mut program_shards = shards(&req["config_states"])?
        .into_iter()
        .filter(|(p, d)| *p != NATIVE_TOKEN_PROGRAM && !d.is_empty());
    let (registration, cfg) = program_shards.next().ok_or("the registry is not deployed on this chain (config account holds no program state)")?;
    if program_shards.next().is_some() { return Err("config account holds more than one program's state".into()); }
    if cfg.len() != CONFIG_STATE_SIZE { return Err(format!("config state is {} bytes, expected {CONFIG_STATE_SIZE} (another program generation)", cfg.len())); }
    // ConfigState (borsh): merkle_program_id[32] tree_id[32] price_per_unit u128 treasury[32]
    // total_registrations u64 max_total_rate u64 current_total_rate u64 active_sec u32 grace_sec u32 min_rate u64 max_rate u64
    let merkle = b32_at(&cfg, 0);
    let tree_id = b32_at(&cfg, 32);
    let o = 32 + 32 + 16 + 32;
    let main = derive_pda(&registration, &combine_seeds(&[&label_seed("main"), &tree_id]));
    let membership = derive_pda(&registration, &combine_seeds(&[&label_seed("membership"), &tree_id, &commitment]));
    Ok(json!({
        "ok": true,
        "registration_program": b58_encode(&registration),
        "merkle_program": b58_encode(&merkle),
        "main_account": b58_encode(&main),
        "membership_account": b58_encode(&membership),
        "total_registrations": u64_at(&cfg, o),
        "active_sec": u32_at(&cfg, o + 24),
        "grace_sec": u32_at(&cfg, o + 28),
        "min_rate": u64_at(&cfg, o + 32),
        "max_rate": u64_at(&cfg, o + 40),
    }))
}

fn read_sparse_node(data: &[u8], level: usize, index: usize, default: &[u8; 32]) -> [u8; 32] {
    if data.len() < 2 { return *default; }
    let count = u16::from_le_bytes([data[0], data[1]]) as usize;
    if data.len() < 2 + count * 34 { return *default; }
    let target = (((1usize << level) - 1) + index) as u16;
    let (mut lo, mut hi) = (0usize, count);
    while lo < hi {
        let mid = lo + (hi - lo) / 2;
        let at = 2 + mid * 34;
        let off = u16::from_le_bytes([data[at], data[at + 1]]);
        if off < target { lo = mid + 1; } else if off > target { hi = mid; } else { return data[at + 2..at + 34].try_into().unwrap(); }
    }
    *default
}

pub(crate) fn rate_commitment(commitment: &[u8; 32], rate: u64) -> Result<[u8; 32], String> {
    let id = Fr::deserialize_compressed(&commitment[..]).map_err(|e| format!("commitment is not a field element: {e}"))?;
    let leaf = Hasher::<PoseidonHash>::hash_pair(id, Fr::from(rate));
    let mut out = [0u8; 32];
    leaf.serialize_compressed(&mut out[..]).map_err(|e| e.to_string())?;
    Ok(out)
}

/// Step 2: is the phone registered, in which state, and what a proof needs. Request
/// {"commitment":hex,"registration_program":b58,"merkle_program":b58,"membership_states":{…}|null,
///  "main_states":{…},"now_ms":N}. The leaf index isn't stored anywhere; the tree is scanned for
/// poseidon(commitment, rate_limit), which also proves the leaf is ours.
pub(crate) fn witness(req: &Value) -> Result<Value, String> {
    let commitment = hex_to_bytes32(req["commitment"].as_str().unwrap_or("")).ok_or("commitment: expected 32-byte hex")?;
    let registration = b58_decode32(req["registration_program"].as_str().unwrap_or("")).ok_or("registration_program: expected base58")?;
    let merkle = b58_decode32(req["merkle_program"].as_str().unwrap_or("")).ok_or("merkle_program: expected base58")?;
    let now_ms = req["now_ms"].as_u64().unwrap_or(0);

    let Some(m) = shard_of(&req["membership_states"], &registration)? else {
        return Ok(json!({"ok": true, "registered": false}));
    };
    if m.len() < MEMBERSHIP_STATE_SIZE { return Err(format!("membership account is {} bytes", m.len())); }
    // MembershipState (borsh): rate_limit u64, id_commitment[32], grace_start_ms u64, active_sec u32, grace_sec u32
    let rate = u64_at(&m, 0);
    if b32_at(&m, 8) != commitment { return Err("the membership account holds another commitment".into()); }
    let grace_start_ms = u64_at(&m, 40);
    let grace_ms = u32_at(&m, 52) as u64 * 1000;
    let state = if now_ms >= grace_start_ms + grace_ms { "expired" } else if now_ms >= grace_start_ms { "grace_period" } else { "active" };

    let main = shard_of(&req["main_states"], &merkle)?.ok_or("the tree's main account holds no merkle state")?;
    if main.len() < OFFSET_TREE_DATA { return Err("tree main account too short".into()); }
    let depth = main[OFFSET_DEPTH] as usize;
    if depth != TREE_DEPTH { return Err(format!("tree depth {depth}, expected {TREE_DEPTH}")); }
    let next_index = u64_at(&main, OFFSET_NEXT_INDEX);
    let defaults: Vec<[u8; 32]> = (0..=depth).map(|l| b32_at(&main, OFFSET_CACHED_NODES + l * 32)).collect();
    let tree = &main[OFFSET_TREE_DATA..];
    let node = |level: usize, i: u64| read_sparse_node(tree, level, i as usize, &defaults[level]);

    let leaf = rate_commitment(&commitment, rate)?;
    let leaf_index = (0..next_index.min(1 << depth)).find(|&i| node(depth, i) == leaf)
        .ok_or("registered, but its leaf isn't in the tree yet (or was erased)")?;
    let mut elements = Vec::with_capacity(depth);
    let mut indices = Vec::with_capacity(depth);
    let mut idx = leaf_index;
    for i in 0..depth {
        indices.push(idx % 2);
        elements.push(bytes_to_hex(&node(depth - i, idx ^ 1)));
        idx /= 2;
    }
    let root = b32_at(&main, OFFSET_ROOT);
    let mut roots = vec![bytes_to_hex(&root)];
    for k in 0..ROOT_HISTORY_SIZE {
        let r = b32_at(&main, OFFSET_ROOT_HISTORY + k * 32);
        if r != [0u8; 32] { roots.push(bytes_to_hex(&r)); }
    }
    let mut out = Map::new();
    out.insert("ok".into(), true.into());
    out.insert("registered".into(), true.into());
    out.insert("state".into(), state.into());
    out.insert("rate_limit".into(), rate.into());
    out.insert("leaf_index".into(), leaf_index.into());
    out.insert("leaf".into(), bytes_to_hex(&leaf).into());
    out.insert("depth".into(), depth.into());
    out.insert("path_elements".into(), elements.into());
    out.insert("path_indices".into(), indices.into());
    out.insert("root".into(), bytes_to_hex(&root).into());
    // what a proof's root is compared with: the registry's roots lifted to the circuit's depth
    let circuit: Vec<String> = roots.iter().map(|r| crate::proof::depth_bridge::fold_root(r, depth)).collect();
    out.insert("valid_roots".into(), roots.into());
    out.insert("circuit_roots".into(), circuit.into());
    out.insert("members".into(), next_index.into());
    out.insert("grace_start_ms".into(), grace_start_ms.into());
    out.insert("expires_ms".into(), (grace_start_ms + grace_ms).into());
    Ok(Value::Object(out))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn base58_round_trips_the_registry_config() {
        let cfg = hex_to_bytes32("e72240617cdefc92c4f7ec302bbc0127e74ea426ec5680fcea4ba3058071c834").unwrap();
        assert_eq!(b58_encode(&cfg), "GZFUHLEcsGeQFXHeKJGGGWXU1meq385vXGYqnQttW26P");
        assert_eq!(b58_decode32("GZFUHLEcsGeQFXHeKJGGGWXU1meq385vXGYqnQttW26P").unwrap(), cfg);
    }
}
