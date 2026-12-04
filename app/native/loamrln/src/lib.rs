//! loamrln: RLN proofs on the phone, for the Loam app's delivery node (loam-transport ADR 0024).
//!
//! The crypto is logos-rln-module's `proof.rs`, vendored unchanged (stateless zerokit 3.0, depth-10
//! circuit), so a proof made here is byte-compatible with one made by Basecamp's rln_module. This crate
//! only adds a C ABI: JSON in, JSON out, every call timed. The membership (secret, leaf, Merkle path,
//! message-id slots) is the caller's business; nothing here is stored.
#![allow(dead_code)]

mod chain;
mod proof;
mod registry_id;

use std::ffi::{c_char, CStr, CString};
use std::time::Instant;

use serde_json::{json, Value};

fn out(v: Value) -> *mut c_char {
    CString::new(v.to_string()).unwrap_or_default().into_raw()
}
fn err(kind: &str, msg: impl Into<String>) -> *mut c_char {
    out(json!({"ok": false, "class": kind, "error": msg.into()}))
}
fn parse(req: *const c_char) -> Result<Value, String> {
    if req.is_null() { return Err("null request".into()); }
    let s = unsafe { CStr::from_ptr(req) }.to_str().map_err(|e| e.to_string())?;
    serde_json::from_str(s).map_err(|e| e.to_string())
}
fn guard(f: impl FnOnce() -> *mut c_char + std::panic::UnwindSafe) -> *mut c_char {
    std::panic::catch_unwind(f).unwrap_or_else(|_| err("permanent", "panic in loamrln"))
}
fn proof_err(e: proof::ProofError) -> *mut c_char {
    match e {
        proof::ProofError::BadInput(m) => err("permanent", m),
        proof::ProofError::Engine(m) => err("transient", m),
    }
}

/// Load the circuit (graph + zkey, ~2 MB, embedded). Returns {"ok":true,"ms":N}. Idempotent; the first
/// proof would do it anyway, this just lets the app do it off the send path and time it.
#[no_mangle]
pub extern "C" fn loamrln_init() -> *mut c_char {
    guard(|| {
        let t = Instant::now();
        proof::warm_up();
        out(json!({"ok": true, "ms": t.elapsed().as_secs_f64() * 1000.0}))
    })
}

/// A fresh identity: {"ok":true,"commitment":hex,"secret":hex} (32-byte LE hex). The caller seals the secret.
#[no_mangle]
pub extern "C" fn loamrln_identity() -> *mut c_char {
    guard(|| match proof::generate_identity() {
        Ok((commitment, secret)) => out(json!({"ok": true, "commitment": commitment, "secret": secret})),
        Err(e) => proof_err(e),
    })
}

/// Prove. Request:
/// {"secret":hex,"rate_limit":u64,"message_id":u64,"path_elements":[hex],"path_indices":[0|1],
///  "depth":N (the registry's; padded up to 10),"signal_hex":hex,"epoch":u64,"rln_identifier":hex}
/// Reply: {"ok":true,"proof_canonical":hex (289 B),"root":hex,"nullifier":hex,"ms":N}
#[no_mangle]
pub extern "C" fn loamrln_prove(req: *const c_char) -> *mut c_char {
    guard(|| {
        let r = match parse(req) { Ok(v) => v, Err(e) => return err("permanent", e) };
        let s = |k: &str| r.get(k).and_then(Value::as_str).unwrap_or("").to_string();
        let n = |k: &str| r.get(k).and_then(Value::as_u64).unwrap_or(0);
        let mut elements: Vec<String> = r.get("path_elements").and_then(Value::as_array)
            .map(|a| a.iter().filter_map(|v| v.as_str().map(str::to_string)).collect()).unwrap_or_default();
        let mut indices: Vec<u8> = r.get("path_indices").and_then(Value::as_array)
            .map(|a| a.iter().filter_map(|v| v.as_u64().map(|x| x as u8)).collect()).unwrap_or_default();
        let depth = r.get("depth").and_then(Value::as_u64).map(|d| d as usize).unwrap_or(elements.len());
        proof::depth_bridge::pad_path(&mut elements, &mut indices, depth);
        let Some(rln_id) = registry_id::hex_to_bytes32(&s("rln_identifier")) else {
            return err("permanent", "rln_identifier: expected 32-byte hex");
        };
        let Some(signal) = registry_id::hex_to_vec(&s("signal_hex")) else {
            return err("permanent", "signal_hex: not hex");
        };
        let material = proof::WitnessMaterial {
            identity_secret_hash_hex: s("secret"),
            rate_limit: n("rate_limit"),
            message_id: n("message_id"),
            path_elements_hex: elements,
            path_indices: indices,
        };
        let t = Instant::now();
        match proof::generate(&material, &signal, n("epoch"), &rln_id) {
            Ok(p) => out(json!({
                "ok": true,
                "proof_canonical": p.canonical_hex(),
                "root": registry_id::bytes_to_hex(&p.root()),
                "nullifier": registry_id::bytes_to_hex(&p.nullifier()),
                "ms": t.elapsed().as_secs_f64() * 1000.0,
            })),
            Err(e) => proof_err(e),
        }
    })
}

/// Verify. Request: {"proof":hex (canonical or spec shape),"signal_hex":hex,"roots":[hex],"depth":N}
/// Reply: {"ok":true,"valid":bool,"ms":N}. Roots of a shallower registry are folded up to depth 10.
#[no_mangle]
pub extern "C" fn loamrln_verify(req: *const c_char) -> *mut c_char {
    guard(|| {
        let r = match parse(req) { Ok(v) => v, Err(e) => return err("permanent", e) };
        let p = match proof::RateLimitProof::from_json(&r) { Ok(p) => p, Err(e) => return proof_err(e) };
        let Some(signal) = r.get("signal_hex").and_then(Value::as_str).and_then(registry_id::hex_to_vec) else {
            return err("permanent", "signal_hex: not hex");
        };
        let depth = r.get("depth").and_then(Value::as_u64).map(|d| d as usize).unwrap_or(proof::RLN_TREE_DEPTH);
        let roots: Vec<[u8; 32]> = r.get("roots").and_then(Value::as_array).map(|a| a.iter()
            .filter_map(Value::as_str)
            .filter_map(|h| registry_id::hex_to_bytes32(&proof::depth_bridge::fold_root(h, depth)))
            .collect()).unwrap_or_default();
        let t = Instant::now();
        match proof::verify(&p, &signal, &roots) {
            Ok(valid) => out(json!({"ok": true, "valid": valid, "ms": t.elapsed().as_secs_f64() * 1000.0})),
            Err(e) => proof_err(e),
        }
    })
}

/// Free a string any loamrln_* call returned.
#[no_mangle]
pub extern "C" fn loamrln_free(s: *mut c_char) {
    if !s.is_null() { unsafe { drop(CString::from_raw(s)); } }
}

/// The phone's membership from the chain (chain.rs). Request {"op":"accounts",…} → the accounts to read;
/// {"op":"witness",…} → registered?, state, rate limit, leaf, Merkle path, valid roots. No I/O here: the
/// app fetches the accounts (sequencer getAccount) and passes their data.actor_states in.
#[no_mangle]
pub extern "C" fn loamrln_chain(req: *const c_char) -> *mut c_char {
    guard(|| {
        let r = match parse(req) { Ok(v) => v, Err(e) => return err("permanent", e) };
        let res = match r.get("op").and_then(Value::as_str) {
            Some("accounts") => chain::accounts(&r),
            Some("witness") => chain::witness(&r),
            _ => Err("op: expected accounts or witness".into()),
        };
        match res { Ok(v) => out(v), Err(e) => err("permanent", e) }
    })
}
