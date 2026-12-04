// The phone's RLN membership (loam-transport ADR 0025).
//
// The phone's identity is made on the phone (the native plugin, loam_rln.c) and its secret never
// leaves it. To be a REAL member it needs two things nobody else can do for it here:
//   1. registration: a hub running loam_core (rlnSponsorServe) hears our request on SPONSOR_TOPIC and
//      asks the network's membership allocator to register our PUBLIC commitment (the allocator pays);
//   2. the witness: we read the registry on the LEZ chain ourselves (sequencer getAccount) — our
//      membership account and the tree — and libloamrln (chain.rs) turns that into the leaf, the
//      Merkle path and the valid roots. The plugin proves with that from then on.
// We trust the chain, not the hub: the hub's answer only shows progress and errors.

import { NativeModules } from "react-native";

export const SPONSOR_TOPIC = "/loam/1/rln-sponsor/json";
const SEQUENCER = "https://testnet.lez.logos.co/";
const CONFIG_ACCOUNT = "GZFUHLEcsGeQFXHeKJGGGWXU1meq385vXGYqnQttW26P";   // logos:testnet:e7224061… (relay registry)
const ASK_EVERY_MS = 30 * 60_000;      // ask a hub again while not registered
const CHECK_REGISTERED_MS = 10 * 60_000;  // the roots window holds 5 roots: refresh the path
const CHECK_WAITING_MS = 2 * 60_000;     // while asking: registration takes minutes

export type Membership = {
  phase: "unknown" | "checking" | "not registered" | "asking" | "registered" | "expired" | "error";
  detail?: string;
  leaf?: number;
  state?: string;            // active | grace_period | expired
  expiresMs?: number;
  members?: number;
  checkedMs?: number;
  askedMs?: number;
  hub?: { state: string; leafIndex?: number; kind?: string; error?: string; atMs: number };
};

type Deps = {
  publish: (topic: string, bytes: Uint8Array) => Promise<void>;
  commitment: () => Promise<string>;          // the plugin's full commitment ("" = no plugin)
  onChange: (m: Membership) => void;
  mark?: (s: string) => void;
};

let m: Membership = { phase: "unknown" };
let deps: Deps | null = null;
let accounts: any = null;
let accountsAt = 0;
let timer: any = null;
let running = false;

function update(p: Partial<Membership>) { m = { ...m, ...p }; deps?.onChange(m); }
export function membership(): Membership { return m; }

async function getActorStates(account: string): Promise<any> {
  const ctl = new AbortController();
  const t = setTimeout(() => ctl.abort(), 20_000);
  try {
    const r = await fetch(SEQUENCER, {
      method: "POST", headers: { "Content-Type": "application/json" }, signal: ctl.signal,
      body: JSON.stringify({ jsonrpc: "2.0", id: 1, method: "getAccount", params: [account] }),
    });
    const j = await r.json();
    if (j.error) throw new Error("getAccount: " + JSON.stringify(j.error).slice(0, 120));
    return j.result?.data?.actor_states ?? null;   // null = no such account (yet)
  } finally { clearTimeout(t); }
}

async function chain(req: any): Promise<any> {
  const LM = (NativeModules as any).LogosMessaging;
  if (!LM || typeof LM.rlnChain !== "function") throw new Error("this build has no rlnChain");
  const out = JSON.parse(String(await LM.rlnChain(JSON.stringify(req))));
  if (!out.ok) throw new Error(out.error || "rlnChain failed");
  return out;
}

// One pass: read the chain; if we're not registered, ask a hub (at most every ASK_EVERY_MS).
export async function checkMembership(force = false): Promise<Membership> {
  if (!deps || running) return m;
  running = true;
  try {
    const c = await deps.commitment();
    if (!c || c.length !== 64) { update({ phase: "unknown", detail: "the RLN plugin isn't running" }); return m; }
    update({ phase: m.phase === "unknown" ? "checking" : m.phase });
    if (!accounts || Date.now() - accountsAt > 6 * 3600_000) {
      accounts = await chain({ op: "accounts", commitment: c, config_states: await getActorStates(CONFIG_ACCOUNT) });
      accountsAt = Date.now();
    }
    const [mem, main] = await Promise.all([getActorStates(accounts.membership_account), getActorStates(accounts.main_account)]);
    const w = await chain({ op: "witness", commitment: c, registration_program: accounts.registration_program,
      merkle_program: accounts.merkle_program, membership_states: mem, main_states: main, now_ms: Date.now() });
    if (w.registered) {
      const expired = w.state === "expired";
      update({ phase: expired ? "expired" : "registered", leaf: w.leaf_index, state: w.state, expiresMs: w.expires_ms,
        members: w.members, checkedMs: Date.now(), detail: undefined });
      if (!expired) return m;
      // expired: renewal = a new registration is out of scope for now; say so
      update({ detail: "membership expired; a new one needs a new identity (not automated yet)" });
      return m;
    }
    update({ phase: "not registered", checkedMs: Date.now(), detail: undefined });
    if (force || !m.askedMs || Date.now() - m.askedMs > ASK_EVERY_MS) {
      await deps.publish(SPONSOR_TOPIC, new TextEncoder().encode(JSON.stringify({ v: 1, op: "sponsor", commitment: c })));
      deps.mark?.("rln: asked a hub to register " + c.slice(0, 12));
      update({ phase: "asking", askedMs: Date.now() });
    } else {
      update({ phase: "asking" });
    }
  } catch (e: any) {
    update({ phase: "error", detail: String(e?.message ?? e).slice(0, 200), checkedMs: Date.now() });
  } finally {
    running = false;
  }
  return m;
}

// Frames on SPONSOR_TOPIC: a hub's answer about OUR commitment (others' requests/answers are ignored).
export async function onSponsorFrames(frames: Uint8Array[]): Promise<void> {
  if (!deps) return;
  let c = "";
  try { c = await deps.commitment(); } catch { return; }
  for (const f of frames) {
    let j: any;
    try { j = JSON.parse(new TextDecoder().decode(f)); } catch { continue; }
    if (!j || j.op !== "sponsored" || j.commitment !== c) continue;
    update({ hub: { state: String(j.state), leafIndex: j.leafIndex, kind: j.kind, error: j.error, atMs: Date.now() } });
    deps.mark?.(`rln: hub says ${j.state}${j.error ? " (" + j.error + ")" : ""}`);
    if (j.state === "granted") setTimeout(() => { checkMembership(); }, 15_000);   // read it from the chain
  }
}

export function startMembership(d: Deps): void {
  deps = d;
  if (timer) return;
  const loop = async () => {
    await checkMembership();
    timer = setTimeout(loop, m.phase === "registered" ? CHECK_REGISTERED_MS : CHECK_WAITING_MS);
  };
  timer = setTimeout(loop, 20_000);   // after the node is up
}
