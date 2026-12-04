//! cargo run --release --example bench [N]: init + N proofs + 1 verify through the C ABI, as the app calls it.
use std::ffi::{CStr, CString};
fn call(f: extern "C" fn(*const std::ffi::c_char) -> *mut std::ffi::c_char, req: &serde_json::Value) -> serde_json::Value {
    let c = CString::new(req.to_string()).unwrap();
    let p = f(c.as_ptr());
    let v = serde_json::from_str(unsafe { CStr::from_ptr(p) }.to_str().unwrap()).unwrap();
    loamrln::loamrln_free(p);
    v
}
fn take(p: *mut std::ffi::c_char) -> serde_json::Value {
    let v = serde_json::from_str(unsafe { CStr::from_ptr(p) }.to_str().unwrap()).unwrap();
    loamrln::loamrln_free(p);
    v
}
fn main() {
    let n: usize = std::env::args().nth(1).and_then(|s| s.parse().ok()).unwrap_or(20);
    println!("init {}", take(loamrln::loamrln_init()));
    let id = take(loamrln::loamrln_identity());
    let secret = id["secret"].as_str().unwrap().to_string();
    let zero = "00".repeat(32);
    let rln_id = "5e269b6a19fce081f5808b13442dcbc3522197638dd38df5a28bc4e55236b977";
    let mut ms = vec![];
    let mut last = serde_json::Value::Null;
    for i in 0..n {
        let r = call(loamrln::loamrln_prove, &serde_json::json!({
            "secret": secret, "rate_limit": 100, "message_id": i % 100,
            "path_elements": vec![zero.clone(); 9], "path_indices": vec![0; 9], "depth": 9,
            "signal_hex": format!("{:064x}", i), "epoch": 2993956, "rln_identifier": rln_id }));
        assert!(r["ok"].as_bool().unwrap_or(false), "{r}");
        ms.push(r["ms"].as_f64().unwrap());
        last = r;
    }
    ms.sort_by(|a, b| a.partial_cmp(b).unwrap());
    println!("proofs n={n} median={:.0}ms p95={:.0}ms max={:.0}ms bytes={}", ms[n / 2], ms[(n * 95 / 100).min(n - 1)], ms[n - 1],
        last["proof_canonical"].as_str().unwrap().len() / 2);
    let v = call(loamrln::loamrln_verify, &serde_json::json!({
        "proof": last["proof_canonical"], "signal_hex": format!("{:064x}", n - 1), "roots": [last["root"]], "depth": 10 }));
    println!("verify {v}");
}
