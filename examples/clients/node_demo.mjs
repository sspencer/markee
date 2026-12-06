#!/usr/bin/env node
// Scripting markee from Node.js 18+ (zero external dependencies; uses built-in fetch).
//
// Usage:
//   node examples/clients/node_demo.mjs
//   MARKEE_URL=http://127.0.0.1:7433 MARKEE_TOKEN=secret node examples/clients/node_demo.mjs

const BASE_URL = (process.env.MARKEE_URL || "http://127.0.0.1:7433").replace(/\/+$/, "");
const TOKEN = process.env.MARKEE_TOKEN || "";

async function api(method, path, body) {
  const headers = {};
  if (TOKEN) headers["Authorization"] = `Bearer ${TOKEN}`;
  if (body !== undefined) headers["Content-Type"] = "application/json";
  const res = await fetch(`${BASE_URL}${path}`, {
    method,
    headers,
    body: body !== undefined ? JSON.stringify(body) : undefined,
  });
  const text = await res.text();
  if (!res.ok) throw new Error(`${method} ${path} -> HTTP ${res.status}: ${text}`);
  return text ? JSON.parse(text) : null;
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function main() {
  const info = await api("GET", "/info");
  const w = info.width || 72;
  console.log(`Connected to markee (${w}x${info.height || 16}) at ${BASE_URL}`);

  // 1. Draw a scene with icon, text, and a sparkline.
  await api("POST", "/draw?transition=fade", [
    { op: "clear" },
    { op: "icon", name: "bolt", x: 2, y: 4, color: "#44dd66" },
    { op: "text", x: 12, y: 1, text: "NODE.JS", font: "3x5", color: "#44dd66" },
    { op: "text", x: 12, y: 9, text: "READY", font: "3x5", color: "#c8d0dc" },
    {
      op: "sparkline",
      x: Math.max(40, w - 28),
      y: 2,
      w: 26,
      h: 12,
      values: [2, 5, 4, 8, 6, 10, 9, 12],
      color: "#38e8b0",
    },
  ]);
  await sleep(2000);

  // 2. Show a 3-second transient notification (previous scene auto-restores).
  await api("POST", "/notify", {
    text: "HELLO NODE!",
    color: "#ffcc00",
    ttl: 3,
    sound: "chime",
  });
  await sleep(3200);

  // 3. Interactive click counter via long-polling /events.
  let since = (await api("GET", "/events?since=0")).last_id || 0;
  let clicks = 0;
  const drawCounter = () =>
    api("POST", "/draw", [
      { op: "clear" },
      { op: "text", y: 1, text: "CLICK MARKEE", font: "3x5", color: "#9aa4b0" },
      { op: "text", y: 8, text: `CLICKS: ${clicks}`, font: "6x8", color: "#44dd66" },
    ]);

  await drawCounter();
  console.log("Click the markee display (Ctrl-C to exit)...");
  for (;;) {
    const ev = await api("GET", `/events?since=${since}&wait=5000`);
    since = ev.last_id || since;
    for (const item of ev.events || []) {
      if (item.type === "click" || item.type === "button") {
        clicks += 1;
        await drawCounter();
      }
    }
  }
}

main().catch((err) => {
  console.error(`Error: ${err.message}`);
  process.exit(1);
});
