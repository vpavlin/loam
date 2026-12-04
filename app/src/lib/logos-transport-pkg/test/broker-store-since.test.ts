import assert from "node:assert";
import { SharedDeliveryNode, rxMeta } from "../src/broker.ts";

// A tenant's store pull asks only for what's newer than it last saw (minus a 5 min overlap);
// a new tenant gets everything. The mock node records each storeSync's sinceMs.
let router: (t: string, p: any, m?: any) => boolean = () => false;
const calls: Array<Map<string, number> | undefined> = [];
let history: Array<{ topic: string; tsMs: number }> = [];
const node = {
  async start() {}, async subscribe() {}, async unsubscribe() {},
  onReceive(r) { router = r; }, isReady() { return true; },
  async storeSync(cb, topics, sinceMs) {
    calls.push(sinceMs ? new Map(sinceMs) : undefined);
    for (const h of history) if (topics.includes(h.topic)) cb(h.topic, ["x"], rxMeta(h.tsMs * 1e6, "history", "delivery"));
    return { msgs: history.length, events: 0, detail: "" };
  },
};
const b = new SharedDeliveryNode(node);
const T = "/qaku/1/room/proto", U = "/qaku/1/other/proto";
const t = b.registerTenant("qaku", {});
await t.subscribe(T); await t.subscribe(U);
t.onMessage(() => true);

// 1) first pull: nothing seen yet → no since for any topic (full history)
history = [{ topic: T, tsMs: 1_000_000 }, { topic: T, tsMs: 2_000_000 }];
await b.clientStoreSync("qaku");
assert.equal(calls[0]?.size ?? 0, 0, "first pull is a full pull");

// 2) second pull: T from (newest 2,000,000 − 5 min); U still never seen → full
await b.clientStoreSync("qaku");
assert.equal(calls[1]?.get(T), 2_000_000 - 300_000);
assert.equal(calls[1]?.has(U), false, "a topic with nothing received stays a full pull");

// 3) a newer LIVE message moves it forward; a BLE message (no network ts) doesn't
router(T, "live", rxMeta(5_000_000 * 1e6, "relay", "delivery"));
router(T, "ble", rxMeta(0, "", "ble"));
await b.clientStoreSync("qaku");
assert.equal(calls[2]?.get(T), 5_000_000 - 300_000);

// 4) a different (new) tenant on its own topic starts from scratch
const t2 = b.registerTenant("kym", {}); await t2.subscribe("/kym/1/b/proto"); t2.onMessage(() => true);
await b.clientStoreSync("kym");
assert.equal(calls[3]?.size ?? 0, 0, "a new app gets the full history");
console.log("broker-store-since: ok");
