import React, { useEffect, useState } from "react";
import { View, Text, StyleSheet, TouchableOpacity, ScrollView, Switch, TextInput, NativeModules } from "react-native";
import * as SecureStore from "expo-secure-store";
import * as Notifications from "expo-notifications";
import * as Clipboard from "expo-clipboard";
import { serviceBridgeAvailable, lists, approve, deny, revoke, setCache, setMainSign, hdNamespace, Client } from "./src/lib/service-bridge";
import { IdentityCard } from "./src/components/IdentityCard";
import { StorageCard } from "./src/components/StorageCard";
import { getBootState, onBootState, uiAttached, setMeshForced, setTelemetrySecret, setTelemetryEnabled, dismissCrash, setRlnProofsSetting, checkRlnMembership, Mode } from "./src/lib/boot";
import type { Membership } from "./src/lib/rln-membership";
import * as transport from "./src/lib/logos-transport";

// The device-wide shared delivery node runs ONE Loam node in a foreground service; other apps
// bind over AIDL and — once YOU approve them — sync through it. This screen presents the node as
// what it is: a TRANSPORT with several bearers. Each bearer is a card (live stats + its control +
// when/why you'd use it). Matches the desktop loam_ui panel.
// The node itself is brought up by src/lib/boot.ts (from index.js, UI or not) — this is a pure
// view over its state plus the user's actions.
const shortCert = (c: string) => (c ? c.slice(0, 10) + "…" : "?");

export default function App() {
  const [st, setSt] = useState(getBootState());
  const [copied, setCopied] = useState(false);
  const [crashCopied, setCrashCopied] = useState(false);
  const [picked, setPicked] = useState<Mode | null>(null);          // the user's pick (null = what's persisted)
  const [secretDraft, setSecretDraft] = useState<string | null>(null);   // telemetry secret being edited

  useEffect(() => {
    const off = onBootState(setSt);
    setSt(getBootState());
    const detach = uiAttached();
    // Needs a visible Activity — so it's asked here, never from the headless boot.
    Notifications.requestPermissionsAsync().catch(() => { /* */ });
    return () => { off(); detach(); };
  }, []);

  const { status, fg, net, ble, radio, crash, tele, meshForced, teleOn, rln, rlnOn, rlnStarted, rlnMember } = st;
  const runningMode = st.nodeMode;   // the mode the node was started with
  const mode: Mode = picked ?? runningMode ?? "Core";
  const teleSecret = secretDraft ?? st.teleSecret;

  const pick = async (m: Mode) => { try { await SecureStore.setItemAsync("logos-delivery-nodemode", m); } catch { /* */ } setPicked(m); };
  const { pending, granted } = serviceBridgeAvailable() ? lists() : { pending: [] as Client[], granted: [] as any[] };
  const netUp = net.peers > 0;
  // Runtime telemetry config: persist the secret and (re)start telemetry on it (see boot.ts).
  const saveSecret = (secret: string) => { setSecretDraft(secret); void setTelemetrySecret(secret); };
  const toggleTelemetry = (on: boolean) => { void setTelemetryEnabled(on, teleSecret); };
  const bleColor = ble.armed ? (ble.peers > 0 ? C.green : C.amber) : C.inkFaint;

  return (
    <ScrollView style={s.scroll} contentContainerStyle={s.c}>
      <Text style={s.title}>Loam</Text>
      <Text style={s.sub}>the soil your apps grow in</Text>

      {/* Crash report (only after a real crash, until dismissed): scroll, long-press to select, or copy. */}
      {crash ? (
        <View style={s.bearer}>
          <Text style={s.bName}>Last crash / recent exits</Text>
          <ScrollView style={{ maxHeight: 260 }} nestedScrollEnabled>
            <Text style={s.bStats} selectable>{crash}</Text>
          </ScrollView>
          <View style={{ flexDirection: "row", gap: 16, marginTop: 6 }}>
            <TouchableOpacity onPress={async () => {
              try { await Clipboard.setStringAsync(crash); setCrashCopied(true); setTimeout(() => setCrashCopied(false), 1500); } catch { /* */ }
            }}>
              <Text style={s.copyHint}>{crashCopied ? "copied ✓" : "⧉ copy"}</Text>
            </TouchableOpacity>
            <TouchableOpacity onPress={() => { void dismissCrash(); }}>
              <Text style={s.copyHint}>dismiss</Text>
            </TouchableOpacity>
          </View>
        </View>
      ) : null}

      {/* overall — tap to copy a full stats dump (on-device bug reports without retyping) */}
      <TouchableOpacity style={s.statusRow} activeOpacity={0.6} onPress={async () => {
        let sInfo: any = null;
        try { sInfo = JSON.parse(await (NativeModules as any).LoamStorage?.info?.()); } catch { /* */ }
        const dump = [
          `Loam  ${new Date().toISOString()}`,
          `status: ${status}`,
          `${fg}`,
          `[logos network] peers:${net.peers} mesh:${net.mesh} rx:${net.rx} mode:${mode}`,
          // the last Store pull (any app's) and the node's topics: a pending topic gets no live messages (2026-11-03)
          `  ${transport.getStoreInfo() || "store: no pull yet"}`,
          (() => { const t = transport.nodeTopicState(); return t ? `  topics: ${t.joined.length} joined${t.pending.length ? `, PENDING: ${t.pending.map((x) => "…" + x.slice(-14)).join("  ")}` : ", none pending"}` : "  topics: —"; })(),
          `[ble mesh] armed:${ble.armed} forced:${ble.forced} nearby:${ble.peers} tx:${ble.tx} rx:${ble.rx} delivered:${ble.delivered} dropped:${ble.dropped}`,
          `  own:  ${ble.own_t.join("  ") || "—"}`,
          `  tx:   ${ble.tx_t.join("  ") || "—"}`,
          `  del:  ${ble.del_t.join("  ") || "—"}`,
          `  drop: ${ble.drop_t.join("  ") || "—"}`,
          `  radio: ${radio || "—"}`,
          rln && rln.installed
            ? `[rln] identity:${rln.identity} proofs:${rln.proofs} errors:${rln.errors} exhausted:${rln.exhausted} init:${rln.initMs}ms` +
              `\n  prove ms: median ${rln.medianMs ?? "-"}  p95 ${rln.p95Ms ?? "-"}  min ${rln.minMs ?? "-"}  max ${rln.maxMs}  mean ${rln.meanMs}  last ${rln.lastMs}  (last ${rln.window ?? 0})` +
              `\n  epoch ${rln.epoch?.index}: used ${rln.epoch?.used}/${rln.rateLimit}  queueMax:${rln.queueMax}${rln.lastError ? "  lastError: " + rln.lastError : ""}` +
              `\n  commitment ${rln.commitmentFull ?? rln.commitment}` +
              `\n  membership: ${memberLine(rlnMember)}  plugin: leaf ${rln.membership?.leaf ?? "-"} ${rln.membership?.state || "-"} root ${rln.membership?.root || "-"}`
            : `[rln] ${rln && rln.unreadable ? "stats unreadable: " + rln.unreadable : rlnStarted ? "plugin not installed" + (rln && rln.why ? " — " + rln.why : "") : "off on this phone"}  install: ${(globalThis as any).__loamRlnInstall ?? "not tried"}`,
          (() => { const c = transport.sendCounts(); const e = Object.entries(c.byApp).sort((a, b) => b[1] - a[1]); return `[sends this window] ${e.length ? e.map(([a, n]) => a + ":" + n).join("  ") : "none"}`; })(),
          storageDump(sInfo),
        ].join("\n");
        try { await Clipboard.setStringAsync(dump); setCopied(true); setTimeout(() => setCopied(false), 1500); } catch { /* */ }
      }}>
        <View style={[s.dot, { backgroundColor: netUp ? C.green : C.amber }]} />
        <Text style={s.status}>{status}</Text>
        <Text style={s.copyHint}>{copied ? "  copied ✓" : "  ⧉ copy"}</Text>
      </TouchableOpacity>

      <Text style={s.label}>SPAM PROTECTION (RLN)</Text>
      <RlnCard rln={rln} on={rlnOn} started={rlnStarted} member={rlnMember} />

      <Text style={s.label}>IDENTITY</Text>
      <IdentityCard />

      <Text style={s.label}>BEARERS</Text>

      {/* ── Logos network (the internet path) ───────────────────────────── */}
      <View style={s.bearer}>
        <View style={s.bHead}>
          <View style={[s.dot, { backgroundColor: netUp ? C.green : C.amber }]} />
          <Text style={s.bName}>Logos network</Text>
          <View style={{ flex: 1 }} />
          <Text style={s.bState}>{netUp ? "connected" : "connecting…"}</Text>
        </View>
        <Text style={s.bStats}>
          {net.peers < 0 ? "—" : `${net.peers} peer${net.peers === 1 ? "" : "s"}`}
          {`   ${net.mesh >= 0 ? net.mesh : 0} in mesh   rx ${net.rx}`}
        </Text>
        <View style={s.modeRow}>
          {(["Edge", "Core"] as Mode[]).map((m) => (
            <TouchableOpacity key={m} style={[s.chip, mode === m && s.chipOn]} onPress={() => pick(m)}>
              <Text style={[s.chipT, mode === m && s.chipTOn]}>{m}</Text>
            </TouchableOpacity>
          ))}
        </View>
        <Text style={s.why}>
          The internet path — reaches anyone on the Logos network, anywhere there's a connection.
          It's how apps sync by default.{"\n"}
          <Text style={s.whyB}>{mode === "Edge" ? "Edge" : "Core"}</Text>
          {mode === "Edge"
            ? " (selected): light on battery & data — right for a phone on mobile or WiFi."
            : " (selected): relays the shard for the whole network — best on stable WiFi + power."}
        </Text>
        {runningMode && mode !== runningMode ? (
          <TouchableOpacity style={[s.btn, s.allow, { marginTop: 8, alignSelf: "flex-start" }]} onPress={() => { try { (NativeModules as any).LoamMesh?.restartApp?.(); } catch { /* */ } }}>
            <Text style={[s.btnT, { color: "#14100C" }]}>Restart Loam to switch to {mode}</Text>
          </TouchableOpacity>
        ) : null}
      </View>

      {/* ── Bluetooth mesh (offline path) ───────────────────────────────── */}
      <View style={s.bearer}>
        <View style={s.bHead}>
          <View style={[s.dot, { backgroundColor: bleColor }]} />
          <Text style={s.bName}>Bluetooth mesh</Text>
          <View style={{ flex: 1 }} />
          <Text style={s.bState}>{ble.forced ? "forced on" : ble.armed ? "armed" : "idle"}</Text>
        </View>
        <Text style={s.bStats}>
          {ble.armed ? `${ble.peers} nearby   tx ${ble.tx}   rx ${ble.rx}` : "not active — arms automatically when needed"}
        </Text>
        {ble.armed && (ble.rx > 0 || ble.dropped > 0) ? (
          <Text style={[s.bStats, { color: ble.dropped > 0 && ble.delivered === 0 ? C.clay : C.inkFaint }]}>
            {`routed: ${ble.delivered} delivered · ${ble.dropped} dropped (unowned topic)`}
          </Text>
        ) : null}
        {ble.armed ? (
          <View style={{ marginTop: 4 }}>
            <Text style={[s.bStats, { color: C.inkFaint }]}>{`own:  ${ble.own_t.join("  ") || "—"}`}</Text>
            <Text style={[s.bStats, { color: C.inkFaint }]}>{`tx:   ${ble.tx_t.join("  ") || "—"}`}</Text>
            <Text style={[s.bStats, { color: C.green }]}>{`del:  ${ble.del_t.join("  ") || "—"}`}</Text>
            <Text style={[s.bStats, { color: C.clay }]}>{`drop: ${ble.drop_t.join("  ") || "—"}`}</Text>
            <Text style={[s.bStats, { color: C.inkFaint }]} selectable>{`radio: ${radio || "—"}`}</Text>
          </View>
        ) : null}
        <View style={s.ctrlRow}>
          <Text style={s.ctrlLabel}>Force on</Text>
          <Switch
            value={meshForced}
            trackColor={{ true: "#4E8A3C", false: "#3A2E20" }}
            onValueChange={setMeshForced}
          />
        </View>
        <Text style={s.why}>
          No internet needed — nearby phones sync directly, phone-to-phone, over Bluetooth. It
          auto-arms when the Logos path drops (a dead zone, a basement, a conference WiFi that's
          drowning) and heals back to the network the moment it returns. Force it on to test the
          mesh with the internet still up.
        </Text>
      </View>

      {/* ── Logos Storage (files for apps, background downloads) ──────────── */}
      <StorageCard s={s} C={C} />

      {/* ── LoRa (planned) ──────────────────────────────────────────────── */}
      <View style={[s.bearer, s.bearerPlanned]}>
        <View style={s.bHead}>
          <View style={[s.dot, { backgroundColor: C.inkFaint }]} />
          <Text style={[s.bName, { color: C.inkSoft }]}>LoRa</Text>
          <View style={{ flex: 1 }} />
          <Text style={s.bState}>planned</Text>
        </View>
        <Text style={s.why}>
          Long-range, low-power radio — kilometres, off-grid, no phones-in-a-room required. A future
          bearer: apps won't change, it just becomes another pipe Loam fans writes across.
        </Text>
      </View>

      <Text style={s.fg}>{fg}</Text>

      {/* Telemetry (diagnostics) — explicit toggle; the secret is kept even when off */}
      <View style={s.teleBox}>
        <View style={s.teleRow}>
          <Text style={[s.teleLabel, { flex: 1 }]}>
            TELEMETRY {tele.enabled ? `· ${tele.buffered ?? 0} buffered · flush ${tele.lastFlush || "—"}` : (teleSecret ? "· off" : "· set a secret")}
          </Text>
          <Switch
            value={teleOn}
            disabled={!teleSecret}
            trackColor={{ true: "#4E8A3C", false: "#3A2E20" }}
            onValueChange={toggleTelemetry}
          />
        </View>
        <View style={s.teleRow}>
          <TextInput
            style={s.teleInput}
            value={teleSecret}
            onChangeText={setSecretDraft}
            onSubmitEditing={() => saveSecret(teleSecret)}
            placeholder="shared telemetry secret"
            placeholderTextColor={C.inkFaint}
            autoCapitalize="none"
            autoCorrect={false}
          />
          <TouchableOpacity style={s.teleApply} onPress={() => saveSecret(teleSecret)}>
            <Text style={s.teleApplyT}>Save</Text>
          </TouchableOpacity>
        </View>
        <Text style={s.teleHint}>Buffers node diagnostics offline; flushes to a sealed topic when online. The hub decodes it with the same secret.</Text>
      </View>

      {pending.length > 0 && <>
        <Text style={s.label}>REQUESTS</Text>
        {pending.map((c) => (
          <View key={c.callerKey} style={s.reqCard}>
            <Text style={s.appName}>{c.label}</Text>
            <Text style={s.appMeta}>{c.pkg}{"\n"}identities under “{hdNamespace(c.appId, c.pkg, c.cert).split("|")[0]}” · cert {shortCert(c.cert)}</Text>
            <Text style={s.ask}>wants to use the shared node</Text>
            <View style={s.row2}>
              <TouchableOpacity style={[s.btn, s.deny]} onPress={() => deny(c.callerKey)}><Text style={s.btnT}>Deny</Text></TouchableOpacity>
              <TouchableOpacity style={[s.btn, s.allow]} onPress={() => approve(c.callerKey)}><Text style={[s.btnT, { color: "#14100C" }]}>Allow</Text></TouchableOpacity>
            </View>
          </View>
        ))}
      </>}

      <Text style={s.label}>APPROVED APPS {granted.length ? `(${granted.length})` : ""}</Text>
      {granted.length === 0
        ? <Text style={s.empty}>No apps approved yet. When an app asks to use this node, you'll see a request above.</Text>
        : granted.map((g: any) => (
          <View key={g.callerKey} style={s.grantRow}>
            <View style={{ flex: 1 }}>
              <Text style={s.appName}>{g.label}</Text>
              <Text style={s.appMeta}>{g.pkg} · {shortCert(g.cert)}</Text>
              <View style={s.cacheRow}>
                <Switch
                  value={g.cache !== false}
                  onValueChange={(v) => setCache(g.callerKey, v)}
                  trackColor={{ true: "#4E8A3C", false: "#3A2E20" }}
                />
                <Text style={s.cacheLabel}>
                  {g.cache === false ? "Cache off" : `Cache while closed · ${g.buffered} waiting`}
                </Text>
              </View>
              <View style={s.cacheRow}>
                <Switch
                  value={g.mainSign === true}
                  onValueChange={(v) => setMainSign(g.callerKey, v)}
                  trackColor={{ true: "#4E8A3C", false: "#3A2E20" }}
                />
                <Text style={s.cacheLabel}>{g.mainSign ? "Can sign as your main identity" : "Can't sign as your main identity"}</Text>
              </View>
              <Text style={[s.appMeta, { marginTop: 4 }]}>identities under “{hdNamespace(g.appId, g.pkg, g.cert).split("|")[0]}”</Text>
            </View>
            <TouchableOpacity style={[s.btn, s.deny]} onPress={() => revoke(g.callerKey)}><Text style={s.btnT}>Revoke</Text></TouchableOpacity>
          </View>
        ))}

      <Text style={s.note}>One shared Loam node per phone, behind a consent gate — so ten apps don't each run ten radios. Every sealed write is fanned across all bearers and deduped, so a message over the network and the same over Bluetooth fold to one. Data lives on your device as sealed bytes; Loam only ever moves ciphertext. “Cache while closed” lets the node hold an app's messages while it isn't running, so it opens faster with less re-sync.</Text>
    </ScrollView>
  );
}

// Loam design language — the warm "soil & sprout" palette from vpavlin.github.io/loam.
// The phone's RLN: this window's use of the shared limit, and how long a proof takes here (ADR 0024).
function mmss(sec: number) { const v = Math.max(0, Math.floor(sec || 0)); return `${Math.floor(v / 60)}:${String(v % 60).padStart(2, "0")}`; }
// Loam's Storage for the copyable stats: the node, then each running and recently finished job with what
// its dials and manifest lookup answered (StorageEngine job notes) — why an app's fetch failed.
function storageDump(i: any): string {
  if (!i) return "[storage] no info";
  const mb = (n: number) => (n / 1048576).toFixed(1);
  const lines = [`[storage] ${i.enabled === false ? "off" : i.state ?? "?"} running:${!!i.running} online:${!!i.online} cache ${i.cacheFiles ?? 0} files ${mb(i.cacheBytes ?? 0)}/${mb(i.cacheCap ?? 0)} MB${i.nodeError ? " nodeError: " + i.nodeError : ""}`];
  for (const j of [...(i.jobs ?? []), ...(i.recent ?? [])]) {
    lines.push(`  …${String(j.cid).slice(-10)} ${j.state} ${mb(j.bytes ?? 0)}/${mb(j.total ?? 0)} MB${j.apps ? " for " + j.apps.join(",") : ""}${j.error ? " — " + j.error : ""}${j.agoS != null ? ` (${j.agoS}s ago)` : ""}${j.restarts ? ` restarts:${j.restarts}` : ""}`);
    for (const n of j.notes ?? []) lines.push(`      ${n}`);
  }
  return lines.join("\n");
}
function memberLine(m: Membership): string {
  const ago = (t?: number) => (t ? `${Math.round((Date.now() - t) / 1000)}s ago` : "never");
  const hub = m.hub ? `  hub: ${m.hub.state}${m.hub.kind ? "/" + m.hub.kind : ""}${m.hub.error ? " — " + m.hub.error : ""} (${ago(m.hub.atMs)})` : "";
  const leaf = m.leaf != null ? ` leaf ${m.leaf} of ${m.members}` : "";
  const until = m.expiresMs ? ` until ${new Date(m.expiresMs).toISOString().slice(0, 10)}` : "";
  return `${m.phase}${leaf}${m.state ? " " + m.state : ""}${until}${m.detail ? " — " + m.detail : ""}  checked ${ago(m.checkedMs)}  asked ${ago(m.askedMs)}${hub}`;
}
// What the membership card line says, in words.
function memberText(m: Membership | undefined): string {
  if (!m) return "";
  switch (m.phase) {
    case "registered": return `Member #${m.leaf} · valid until ${m.expiresMs ? new Date(m.expiresMs).toLocaleDateString() : "?"}${m.state === "grace_period" ? " (grace period)" : ""}`;
    case "asking": return m.hub && m.hub.state === "failed" ? `Not registered yet · the hub couldn't: ${m.hub.error || m.hub.kind}` : "Not registered yet · asked a hub to register this phone (takes a few minutes)";
    case "not registered": return "Not registered yet";
    case "expired": return "Membership expired";
    case "error": return `Couldn't read the membership: ${m.detail}`;
    case "checking": return "Checking the membership…";
    default: return "";
  }
}
function RlnCard({ rln, on, started, member }: { rln: any; on: boolean; started: boolean; member?: Membership }) {
  const [now, setNow] = useState(Date.now());
  const [at, setAt] = useState(Date.now());
  useEffect(() => { setAt(Date.now()); }, [rln]);
  useEffect(() => { const t = setInterval(() => setNow(Date.now()), 1000); return () => clearInterval(t); }, []);
  const proving = !!(rln && rln.installed && rln.proving);
  const ep = proving ? rln.epoch : null;
  const limit = (rln && rln.rateLimit) || 100;
  const used = ep ? ep.used : 0;
  const frac = Math.min(1, used / limit);
  const left = ep ? ep.endsInSec - (now - at) / 1000 : 0;
  const barColor = frac >= 1 ? C.red : frac >= 0.8 ? C.amber : C.green;
  const head = !started ? "Off on this phone" : proving ? "On · proofs made on this phone"
    : rln && rln.installed ? (member?.phase === "registered" ? "Registered · restart Loam to start proofs" : "Waiting for a membership · no proofs yet")
    : rln && rln.unreadable ? "On · stats unreadable (copy the stats)" : "Not available";
  const needRestart = on !== started || (started && !proving && rln && rln.installed && member?.phase === "registered");
    return (
    <View style={s.bearer}>
      <View style={s.bHead}>
        <View style={[s.dot, { backgroundColor: started && proving ? C.green : C.amber }]} />
        <Text style={s.bName}>{head}</Text>
        <View style={{ flex: 1 }} />
        <Text style={s.bState}>{limit} msgs / 10 min</Text>
      </View>
      {ep ? (
        <>
          <View style={s.rlnTrack}><View style={[s.rlnFill, { width: `${frac * 100}%`, backgroundColor: barColor }]} /></View>
          <Text style={s.bStats}>{`Sent ${used} of ${limit} this window · ${Math.max(0, limit - used)} left · next window in ${mmss(left)}`}</Text>
          <Text style={s.bStats}>{rln.proofs ? `Proof: ${rln.medianMs} ms typical, ${rln.p95Ms} ms slow (p95), ${rln.maxMs} ms worst · ${rln.proofs} made` : "No proofs yet — they're made when an app sends."}</Text>
        </>
      ) : null}
      {started && rln && rln.installed && member ? (
        <TouchableOpacity onPress={() => checkRlnMembership()}>
          <Text style={[s.bStats, member.phase === "registered" ? { color: C.sprout } : null]}>{memberText(member) || "Membership: not checked yet"} · tap to check</Text>
        </TouchableOpacity>
      ) : null}
      <View style={s.ctrlRow}>
        <Text style={s.ctrlLabel}>Make proofs on this phone</Text>
        <Switch value={on} onValueChange={(v) => { void setRlnProofsSetting(v); }} />
      </View>
      {needRestart ? (
        <TouchableOpacity style={[s.btn, s.allow, { marginTop: 8, alignSelf: "flex-start", paddingHorizontal: 14 }]} onPress={() => { try { (NativeModules as any).LoamMesh?.restartApp?.(); } catch { /* */ } }}>
          <Text style={[s.btnT, { color: "#14100C" }]}>Restart Loam to apply</Text>
        </TouchableOpacity>
      ) : null}
      <Text style={s.why}>
        Every message on the Logos network will need a proof that its sender stays within a limit; all apps on this phone share it.
        {rln && rln.installed ? (member && member.phase === "registered"
          ? " This phone's identity is registered in the network's registry; the secret never leaves the phone. The network doesn't check proofs yet."
          : " Until this phone's identity is registered, messages go without proofs. A hub asks the network to register it (free); nothing secret leaves the phone.") : ""}
      </Text>
    </View>
  );
}

const C = {
  ground: "#14100C", surface: "#1E1813", tileMid: "#2C2318", tileTop: "#3A2E20",
  ink: "#ECE5D6", inkSoft: "#A08E76", inkFaint: "#7C6D58",
  green: "#5CB636", sprout: "#8ECB6F", greenBright: "#9CE873", clay: "#D2894E", amber: "#D2894E", red: "#D2544E",
};
const s = StyleSheet.create({
  scroll: { flex: 1, backgroundColor: C.ground },
  c: { alignItems: "stretch", padding: 20, paddingTop: 60, paddingBottom: 48 },
  title: { color: C.ink, fontSize: 30, fontWeight: "800", letterSpacing: -0.5, textAlign: "center" },
  sub: { color: C.sprout, fontSize: 13, marginBottom: 20, fontFamily: "monospace", letterSpacing: 1, textAlign: "center" },
  statusRow: { flexDirection: "row", alignItems: "center", justifyContent: "center", gap: 8 },
  status: { color: C.inkSoft, fontSize: 14 },
  copyHint: { color: C.green, fontSize: 11, fontFamily: "monospace" },
  dot: { width: 9, height: 9, borderRadius: 5 },
  teleBox: { marginTop: 14, backgroundColor: C.surface, borderColor: C.tileTop, borderWidth: 1, borderRadius: 12, padding: 12, gap: 8 },
  teleLabel: { color: C.inkFaint, fontSize: 11, fontFamily: "monospace", letterSpacing: 1.2 },
  teleRow: { flexDirection: "row", alignItems: "center", gap: 8 },
  teleInput: { flex: 1, backgroundColor: C.tileMid, borderColor: C.tileTop, borderWidth: 1, borderRadius: 8, paddingHorizontal: 10, paddingVertical: 8, color: C.ink, fontFamily: "monospace", fontSize: 12 },
  teleApply: { backgroundColor: C.green, borderRadius: 8, paddingHorizontal: 14, paddingVertical: 9 },
  teleApplyT: { color: C.ground, fontWeight: "700", fontSize: 13 },
  teleHint: { color: C.inkFaint, fontSize: 10, lineHeight: 14 },
  label: { color: C.inkFaint, fontSize: 11, fontFamily: "monospace", letterSpacing: 1.5, marginTop: 26, marginBottom: 10 },
  // bearer card
  bearer: { backgroundColor: C.surface, borderColor: C.tileMid, borderWidth: 1, borderRadius: 14, padding: 16, marginBottom: 12 },
  bearerPlanned: { opacity: 0.6, borderStyle: "dashed" },
  bHead: { flexDirection: "row", alignItems: "center", gap: 8 },
  bName: { color: C.ink, fontSize: 16, fontWeight: "700" },
  bState: { color: C.inkFaint, fontSize: 11, fontFamily: "monospace" },
  bStats: { color: C.inkSoft, fontSize: 13, fontFamily: "monospace", marginTop: 8 },
  modeRow: { flexDirection: "row", gap: 10, marginTop: 12 },
  chip: { borderColor: C.tileTop, borderWidth: 1, borderRadius: 9, paddingVertical: 7, paddingHorizontal: 24 },
  chipOn: { backgroundColor: C.green, borderColor: C.green },
  chipT: { color: C.inkSoft, fontSize: 14, fontWeight: "700" }, chipTOn: { color: C.ground },
  ctrlRow: { flexDirection: "row", alignItems: "center", justifyContent: "space-between", marginTop: 12 },
  ctrlLabel: { color: C.inkSoft, fontSize: 14, fontWeight: "600" },
  why: { color: C.inkFaint, fontSize: 12, lineHeight: 18, marginTop: 12 },
  rlnTrack: { height: 6, borderRadius: 3, backgroundColor: C.tileMid, marginTop: 12, overflow: "hidden" },
  rlnFill: { height: 6, borderRadius: 3 },
  whyB: { color: C.sprout, fontWeight: "700" },
  fg: { color: C.inkFaint, fontSize: 11, fontFamily: "monospace", marginTop: 8, textAlign: "center" },
  // requests / approved apps
  reqCard: { backgroundColor: C.surface, borderColor: C.green, borderWidth: 1, borderRadius: 12, padding: 16, marginBottom: 10 },
  appName: { color: C.ink, fontSize: 16, fontWeight: "700" },
  appMeta: { color: C.inkSoft, fontSize: 11, fontFamily: "monospace", marginTop: 3 },
  ask: { color: C.sprout, fontSize: 13, marginTop: 8 },
  row2: { flexDirection: "row", gap: 10, marginTop: 12 },
  cacheRow: { flexDirection: "row", alignItems: "center", gap: 8, marginTop: 6 },
  cacheLabel: { color: C.inkSoft, fontSize: 12 },
  btn: { flex: 1, borderRadius: 9, paddingVertical: 11, alignItems: "center" },
  allow: { backgroundColor: C.green }, deny: { borderColor: C.tileTop, borderWidth: 1, backgroundColor: C.tileMid, flex: 0, paddingHorizontal: 20 },
  btnT: { color: C.inkSoft, fontSize: 14, fontWeight: "700" },
  grantRow: { flexDirection: "row", alignItems: "center", backgroundColor: C.surface, borderColor: C.tileMid, borderWidth: 1, borderRadius: 12, padding: 14, marginBottom: 8, gap: 10 },
  empty: { color: C.inkFaint, fontSize: 13, lineHeight: 18 },
  note: { color: C.inkFaint, fontSize: 11, marginTop: 28, textAlign: "center", lineHeight: 17 },
});
