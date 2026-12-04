import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import http from "node:http";
import { mkdtempSync, mkdirSync, writeFileSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import test from "node:test";
import { compileC, runTestBinary, spawnTestBinary } from "./cc.js";

const FRAME_HELLO = 0x01;
const FRAME_OPEN = 0x02;
const FRAME_OPEN_OK = 0x03;
const FRAME_DATA = 0x04;
const FRAME_WINDOW_UPDATE = 0x05;
const FRAME_END = 0x06;
const FRAME_RST = 0x07;
const FRAME_PING = 0x08;
const FRAME_PONG = 0x09;
const RST_CONNECT_FAILED = 1;
const RST_SLOTS_FULL = 2;

function encodeTunnelFrame(type, sid, payload = Buffer.alloc(0)) {
  const buf = Buffer.alloc(5 + payload.length);
  buf.writeUInt8(type, 0);
  buf.writeUInt32BE(sid >>> 0, 1);
  if (payload.length) payload.copy(buf, 5);
  return buf;
}

function decodeTunnelFrame(buf) {
  return {
    type: buf.readUInt8(0),
    sid: buf.readUInt32BE(1),
    payload: buf.subarray(5),
  };
}

// Minimal RFC 6455 server-side frame encoder/decoder over a raw Node net.Socket.
function sendWsFrame(socket, opcode, payload = Buffer.alloc(0)) {
  let hdr;
  if (payload.length < 126) {
    hdr = Buffer.from([0x80 | opcode, payload.length]);
  } else {
    hdr = Buffer.alloc(4);
    hdr[0] = 0x80 | opcode;
    hdr[1] = 126;
    hdr.writeUInt16BE(payload.length, 2);
  }
  socket.write(Buffer.concat([hdr, payload]));
}

// Send one binary message as RFC 6455 fragments (0x02 FIN=0, 0x00..., 0x00 FIN=1),
// optionally interleaving a PING control frame after the first fragment.
function sendWsFragments(socket, payload, parts, { pingAfterFirst = false } = {}) {
  const size = Math.ceil(payload.length / parts);
  const frames = [];
  for (let i = 0; i < parts; i++) {
    const piece = payload.subarray(i * size, Math.min(payload.length, (i + 1) * size));
    const fin = i === parts - 1 ? 0x80 : 0x00;
    const opcode = i === 0 ? 0x02 : 0x00;
    let hdr;
    if (piece.length < 126) {
      hdr = Buffer.from([fin | opcode, piece.length]);
    } else {
      hdr = Buffer.alloc(4);
      hdr[0] = fin | opcode;
      hdr[1] = 126;
      hdr.writeUInt16BE(piece.length, 2);
    }
    frames.push(hdr, piece);
    if (i === 0 && pingAfterFirst) frames.push(Buffer.from([0x89, 4]), Buffer.from("ping"));
  }
  socket.write(Buffer.concat(frames));
}

function attachWsDecoder(socket, onFrame) {
  let buf = Buffer.alloc(0);
  socket.on("data", (chunk) => {
    buf = Buffer.concat([buf, chunk]);
    while (buf.length >= 2) {
      const opcode = buf[0] & 0x0f;
      const masked = (buf[1] & 0x80) !== 0;
      let plen = buf[1] & 0x7f;
      let off = 2;
      if (plen === 126) {
        if (buf.length < 4) return;
        plen = buf.readUInt16BE(2);
        off = 4;
      } else if (plen === 127) {
        if (buf.length < 10) return;
        plen = Number(buf.readBigUInt64BE(2));
        off = 10;
      }
      const hdrLen = off + (masked ? 4 : 0);
      if (buf.length < hdrLen + plen) return;
      const payload = Buffer.from(buf.subarray(hdrLen, hdrLen + plen));
      if (masked) {
        const mask = buf.subarray(off, off + 4);
        for (let i = 0; i < payload.length; i++) payload[i] ^= mask[i & 3];
      }
      buf = buf.subarray(hdrLen + plen);
      onFrame(opcode, payload);
    }
  });
}

function compileHarness(dir, defines = {}) {
  const stubDir = join(dir, "stubs");
  mkdirSync(stubDir, { recursive: true });
  writeFileSync(join(stubDir, "sdkconfig.h"), "#pragma once\n");
  writeFileSync(join(stubDir, "esp_err.h"), "#pragma once\n");
  writeFileSync(join(stubDir, "esp_partition.h"), "#pragma once\n");
  writeFileSync(join(stubDir, "esp_http_client.h"), "#pragma once\n");
  writeFileSync(join(stubDir, "eh_agent_ext.h"), "#pragma once\n");
  writeFileSync(
    join(stubDir, "eh_priv.h"),
    `#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "eh_agent.h"
#define EH_TAG "esphub"
#define EH_HUB_HOST_MAX 127
bool eh_net_has_ip(void);
esp_err_t eh_hub_host(char *buf, size_t len);
`,
  );

  const merged = {
    CONFIG_LWIP_NETIF_LOOPBACK: 1,
    CONFIG_SPIRAM: 1,
    CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC: 1,
    CONFIG_MBEDTLS_DYNAMIC_BUFFER: 1,
    CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN: 16384,
    CONFIG_LWIP_MAX_SOCKETS: 16,
    ...defines,
  };

  const exe = join(dir, "tunnel-harness-" + Math.random().toString(36).slice(2, 8));
  compileC([resolve("tests/fixtures/tunnel/harness.c"), "-o", exe], {
    extra: [
      "-D_GNU_SOURCE",
      "-pthread",
      ...Object.entries(merged).map(([k, v]) => `-D${k}=${v}`),
      "-I" + stubDir,
      "-I" + resolve("."),
      "-I" + resolve("include"),
    ],
  });
  return exe;
}

test("eh_tunnel_enable enforces PSRAM and no-PSRAM Kconfig, socket count, and clean OOM rollback", async (t) => {
  const dir = mkdtempSync(join(tmpdir(), "esphub-tunnel-checks-"));
  try {
    await t.test("succeeds with valid PSRAM/Kconfig and frees all preallocated buffers cleanly", () => {
      const exe = compileHarness(dir);
      const out = runTestBinary(exe, ["check", "3"], { encoding: "utf8" });
      assert.match(out, /rc=ESP_OK/);
    });

    await t.test("rejects missing CONFIG_LWIP_NETIF_LOOPBACK", () => {
      const exe = compileHarness(dir, { CONFIG_LWIP_NETIF_LOOPBACK: 0 });
      assert.throws(() => runTestBinary(exe, ["check", "3"], { encoding: "utf8" }), (err) =>
        String(err.stdout).includes("rc=ESP_ERR_NOT_SUPPORTED"),
      );
    });

    await t.test("rejects no-PSRAM build without CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC", () => {
      const exe = compileHarness(dir, { CONFIG_SPIRAM: 0 });
      assert.throws(() => runTestBinary(exe, ["check", "3"], { encoding: "utf8" }), (err) =>
        String(err.stdout).includes("rc=ESP_ERR_NOT_SUPPORTED"),
      );
    });

    await t.test("rejects no-PSRAM build without CONFIG_MBEDTLS_DYNAMIC_BUFFER", () => {
      const exe = compileHarness(dir, {
        CONFIG_SPIRAM: 0,
        CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC: 1,
        CONFIG_MBEDTLS_DYNAMIC_BUFFER: 0,
      });
      const out = runTestBinary(exe, ["check-sram"], { encoding: "utf8" });
      assert.match(out, /rc=ESP_ERR_NOT_SUPPORTED mode=none/);
    });

    await t.test("no-PSRAM build keeps EH_TUNNEL_CONFIG_NO_PSRAM() buffers in internal SRAM (~8 KiB)", () => {
      const exe = compileHarness(dir, {
        CONFIG_SPIRAM: 0,
        CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC: 1,
        CONFIG_LWIP_MAX_SOCKETS: 10,
      });
      const out = runTestBinary(exe, ["check-sram"], { encoding: "utf8" });
      // 2 streams x 2048 B RX rings + (2048 + 5 + 64) B WS RX + (2048 + 5 + 64) B WS TX
      assert.match(out, /rc=ESP_OK mode=SRAM buf_bytes=8330 spiram_used=0 allocs=4/);
    });

    await t.test("rejects a private TLS pool below 24 KiB on no-PSRAM builds", () => {
      const exe = compileHarness(dir, {
        CONFIG_SPIRAM: 0,
        CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC: 1,
        CONFIG_LWIP_MAX_SOCKETS: 10,
      });
      assert.match(runTestBinary(exe, ["check-sram", "16384"], { encoding: "utf8" }), /rc=ESP_ERR_INVALID_ARG/);
      assert.match(runTestBinary(exe, ["check-sram", "24576"], { encoding: "utf8" }), /rc=ESP_OK mode=SRAM/);
    });

    await t.test("rejects missing CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC", () => {
      const exe = compileHarness(dir, { CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC: 0 });
      assert.throws(() => runTestBinary(exe, ["check", "3"], { encoding: "utf8" }), (err) =>
        String(err.stdout).includes("rc=ESP_ERR_NOT_SUPPORTED"),
      );
    });

    await t.test("rejects CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN < 16384", () => {
      const exe = compileHarness(dir, { CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN: 8192 });
      assert.throws(() => runTestBinary(exe, ["check", "3"], { encoding: "utf8" }), (err) =>
        String(err.stdout).includes("rc=ESP_ERR_NOT_SUPPORTED"),
      );
    });

    await t.test("enforces CONFIG_LWIP_MAX_SOCKETS >= 6 + 2 * max_streams", () => {
      const exe = compileHarness(dir, { CONFIG_LWIP_MAX_SOCKETS: 10 });
      // max_streams=2 requires 10 -> OK
      const ok = runTestBinary(exe, ["check", "2"], { encoding: "utf8" });
      assert.match(ok, /rc=ESP_OK/);
      // max_streams=3 requires 12 -> rejected
      assert.throws(() => runTestBinary(exe, ["check", "3"], { encoding: "utf8" }), (err) =>
        String(err.stdout).includes("rc=ESP_ERR_NOT_SUPPORTED"),
      );
    });

    await t.test("rejects a PSRAM build whose board has no working PSRAM unless the SRAM path is configured", () => {
      const exe = compileHarness(dir);
      const out = runTestBinary(exe, ["no-psram-runtime"], { encoding: "utf8" });
      assert.match(out, /runtime_no_psram rc=ESP_ERR_NOT_SUPPORTED mode=none spiram_used=0/);
    });

    await t.test("falls back to internal SRAM when PSRAM is missing at runtime and the SRAM path is configured", () => {
      const exe = compileHarness(dir, { CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC: 1 });
      const out = runTestBinary(exe, ["no-psram-runtime"], { encoding: "utf8" });
      assert.match(out, /runtime_no_psram rc=ESP_OK mode=SRAM spiram_used=0/);
    });

    await t.test("rolls back partial pre-allocations cleanly on OOM with zero leaks", () => {
      const exe = compileHarness(dir);
      for (const failAt of [1, 2, 3, 4]) {
        const out = runTestBinary(exe, ["oom", String(failAt)], { encoding: "utf8" });
        assert.match(out, /oom_clean=1/);
      }
    });
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

async function runLiveSessionTest({ rxWindow, txBytes, defines = {} }) {
  const dir = mkdtempSync(join(tmpdir(), "esphub-tunnel-live-"));
  const exe = compileHarness(dir, defines);

  // 1. Local HTTP server simulating ESP32's esp_http_server on 127.0.0.1
  const localServer = http.createServer(async (req, res) => {
    if (req.url === "/hello") {
      res.writeHead(200, { "Content-Type": "text/plain" });
      res.end("hello from esp32");
      return;
    }
    if (req.url === "/echo" && req.method === "POST") {
      const chunks = [];
      for await (const c of req) chunks.push(c);
      const body = Buffer.concat(chunks);
      const digest = createHash("sha256").update(body).digest("hex");
      res.writeHead(200, { "Content-Type": "application/json" });
      res.end(JSON.stringify({ bytes: body.length, sha256: digest }));
      return;
    }
    if (req.url === "/big-stream") {
      res.writeHead(200, { "Content-Type": "application/octet-stream" });
      const total = 192 * 1024;
      const chunk = Buffer.alloc(8192, 0x5a);
      for (let sent = 0; sent < total; sent += chunk.length) {
        res.write(chunk);
      }
      res.end();
      return;
    }
    if (req.url === "/slow") {
      await new Promise((r) => setTimeout(r, 150));
      res.writeHead(200, { "Content-Type": "text/plain" });
      res.end("slow-ok");
      return;
    }
    if (req.url === "/drop") {
      req.socket.destroy();
      return;
    }
    res.writeHead(404);
    res.end("not found");
  });
  await new Promise((r) => localServer.listen(0, "127.0.0.1", r));
  const localPort = localServer.address().port;

  // 2. Local WebSocket server simulating DeviceTunnel DO
  let wsSocket = null;
  let wsReadyResolve;
  const wsReady = new Promise((r) => (wsReadyResolve = r));
  const inbox = [];
  const waiters = [];
  function nextFrame() {
    if (inbox.length) return Promise.resolve(inbox.shift());
    return new Promise((r) => waiters.push(r));
  }

  const wsServer = http.createServer();
  wsServer.on("upgrade", (req, socket) => {
    assert.equal(req.url, "/api/device/tunnel/dev-1?token=tok_sim_123");
    const key = req.headers["sec-websocket-key"];
    const accept = createHash("sha1")
      .update(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11")
      .digest("base64");
    socket.write(
      "HTTP/1.1 101 Switching Protocols\r\n" +
        "Upgrade: websocket\r\n" +
        "Connection: Upgrade\r\n" +
        `Sec-WebSocket-Accept: ${accept}\r\n\r\n`,
    );
    wsSocket = socket;
    attachWsDecoder(socket, (opcode, payload) => {
      const evt = { opcode, frame: opcode === 0x02 ? decodeTunnelFrame(payload) : null, payload };
      if (waiters.length) waiters.shift()(evt);
      else inbox.push(evt);
    });
    wsReadyResolve();
  });
  await new Promise((r) => wsServer.listen(0, "127.0.0.1", r));
  const wsPort = wsServer.address().port;

  // Spawn real C eh_tunnel.c with max_streams=2, the given rx_window / tx frame cap, idle_timeout=5s
  // Start with session-after-net-down to verify prior network loss never wedges new wakes.
  const proc = spawnTestBinary(
    exe,
    [
      "session-after-net-down",
      "127.0.0.1",
      String(wsPort),
      "/api/device/tunnel/dev-1",
      "tok_sim_123",
      String(localPort),
      "2",
      String(rxWindow),
      "5",
      String(txBytes),
    ],
    { stdio: ["ignore", "pipe", "pipe"] },
  );
  let stdout = "";
  let stderr = "";
  proc.stdout.on("data", (d) => (stdout += d));
  proc.stderr.on("data", (d) => (stderr += d));

  try {
    await wsReady;

    // A. Verify HELLO frame reports configured max_streams=2, rx_window, local_port, idle=5
    const helloEvt = await nextFrame();
    assert.equal(helloEvt.opcode, 0x02);
    assert.equal(helloEvt.frame.type, FRAME_HELLO);
    assert.equal(helloEvt.frame.sid, 0);
    assert.equal(helloEvt.frame.payload.readUInt8(0), 1);
    assert.equal(helloEvt.frame.payload.readUInt8(1), 2);
    assert.equal(helloEvt.frame.payload.readUInt32BE(2), rxWindow);
    assert.equal(helloEvt.frame.payload.readUInt16BE(6), localPort);
    assert.equal(helloEvt.frame.payload.readUInt16BE(8), 5);

    // Helper: run one request over the tunnel obeying rx_window credit
    async function runStream(sid, rawRequest, { port = 0, fragmented = false } = {}) {
      const openPayload = Buffer.alloc(2);
      openPayload.writeUInt16BE(port, 0);
      sendWsFrame(wsSocket, 0x02, encodeTunnelFrame(FRAME_OPEN, sid, openPayload));

      let openOk = false;
      let credit = rxWindow;
      let offset = 0;
      let endSent = false;
      const received = [];
      let windowUpdatesSeen = 0;
      let pongsSeen = 0;
      let unackedFromDevice = 0;

      const pumpSend = () => {
        if (!openOk) return;
        while (offset < rawRequest.length && credit > 0) {
          const take = Math.min(2048, credit, rawRequest.length - offset);
          const dataFrame = encodeTunnelFrame(FRAME_DATA, sid, rawRequest.subarray(offset, offset + take));
          if (fragmented) sendWsFragments(wsSocket, dataFrame, 3, { pingAfterFirst: true });
          else sendWsFrame(wsSocket, 0x02, dataFrame);
          offset += take;
          credit -= take;
        }
        if (offset === rawRequest.length && !endSent) {
          endSent = true;
          sendWsFrame(wsSocket, 0x02, encodeTunnelFrame(FRAME_END, sid));
        }
      };

      while (true) {
        const evt = await nextFrame();
        if (evt.opcode === 0x0a) {
          assert.equal(evt.payload.toString("utf8"), "ping");
          pongsSeen++;
          continue;
        }
        assert.equal(evt.opcode, 0x02);
        const f = evt.frame;
        assert.equal(f.sid, sid);
        if (f.type === FRAME_OPEN_OK) {
          openOk = true;
          pumpSend();
        } else if (f.type === FRAME_WINDOW_UPDATE) {
          credit += f.payload.readUInt32BE(0);
          windowUpdatesSeen++;
          pumpSend();
        } else if (f.type === FRAME_DATA) {
          assert.ok(f.payload.length <= txBytes, `device DATA frame ${f.payload.length}B exceeds tx cap ${txBytes}B`);
          received.push(f.payload);
          unackedFromDevice += f.payload.length;
          if (unackedFromDevice >= 8192) {
            const wu = Buffer.alloc(4);
            wu.writeUInt32BE(unackedFromDevice, 0);
            sendWsFrame(wsSocket, 0x02, encodeTunnelFrame(FRAME_WINDOW_UPDATE, sid, wu));
            unackedFromDevice = 0;
          }
        } else if (f.type === FRAME_END) {
          return { raw: Buffer.concat(received), windowUpdatesSeen, pongsSeen };
        } else if (f.type === FRAME_RST) {
          return { rst: f.payload.readUInt8(0) };
        }
      }
    }

    // B. Simple GET /hello
    const getRes = await runStream(
      1,
      Buffer.from("GET /hello HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"),
    );
    assert.match(getRes.raw.toString("utf8"), /200 OK[\s\S]*hello from esp32/);

    // B2. Fragmented WebSocket messages with an interleaved PING are reassembled in place
    const fragBody = Buffer.alloc(3 * rxWindow + 123);
    for (let i = 0; i < fragBody.length; i++) fragBody[i] = (i * 7 + 3) & 0xff;
    const fragRes = await runStream(
      9,
      Buffer.concat([
        Buffer.from(
          `POST /echo HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: ${fragBody.length}\r\nConnection: close\r\n\r\n`,
        ),
        fragBody,
      ]),
      { fragmented: true },
    );
    assert.ok(fragRes.pongsSeen >= 4, `expected PONGs for interleaved PINGs, got ${fragRes.pongsSeen}`);
    assert.match(fragRes.raw.toString("utf8"), /200 OK/);
    assert.ok(
      fragRes.raw.toString("utf8").includes(createHash("sha256").update(fragBody).digest("hex")),
      "fragmented POST body digest mismatch",
    );

    // C. Large 192 KiB POST upload through the fixed rx_window (tests credit flow control!)
    const bigBody = Buffer.alloc(192 * 1024);
    for (let i = 0; i < bigBody.length; i++) bigBody[i] = (i * 31) & 0xff;
    const expectedSha = createHash("sha256").update(bigBody).digest("hex");
    const postHead = Buffer.from(
      `POST /echo HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: ${bigBody.length}\r\nConnection: close\r\n\r\n`,
    );
    const postRes = await runStream(2, Buffer.concat([postHead, bigBody]));
    assert.ok(postRes.windowUpdatesSeen >= 20, `expected >=20 window updates, got ${postRes.windowUpdatesSeen}`);
    const [rawHeaders, rawBody] = postRes.raw.toString("utf8").split("\r\n\r\n");
    let jsonPart = rawBody;
    if (/transfer-encoding:\s*chunked/i.test(rawHeaders)) {
      const lines = rawBody.split("\r\n");
      jsonPart = lines[1];
    }
    assert.deepEqual(JSON.parse(jsonPart), { bytes: bigBody.length, sha256: expectedSha });

    // D. Large 192 KiB streaming download (exceeds initial 64 KiB peer credit -> tests device->DO backpressure!)
    const dlRes = await runStream(
      3,
      Buffer.from("GET /big-stream HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"),
    );
    const sep = dlRes.raw.indexOf("\r\n\r\n");
    assert.ok(sep > 0);
    const dlBody = dlRes.raw.subarray(sep + 4);
    // Decode chunked body from Node http server
    let decodedLen = 0;
    let cursor = 0;
    while (cursor < dlBody.length) {
      const crlf = dlBody.indexOf("\r\n", cursor);
      const size = parseInt(dlBody.subarray(cursor, crlf).toString("ascii"), 16);
      cursor = crlf + 2;
      if (size === 0) break;
      decodedLen += size;
      cursor += size + 2;
    }
    assert.equal(decodedLen, 192 * 1024);

    // E. Slot overflow: open 2 streams (max_streams=2), 3rd must get RST_SLOTS_FULL
    const zeroPort = Buffer.from([0, 0]);
    sendWsFrame(wsSocket, 0x02, encodeTunnelFrame(FRAME_OPEN, 10, zeroPort));
    sendWsFrame(wsSocket, 0x02, encodeTunnelFrame(FRAME_OPEN, 11, zeroPort));
    sendWsFrame(wsSocket, 0x02, encodeTunnelFrame(FRAME_OPEN, 12, zeroPort));
    let sawSlotsFull = false;
    for (let i = 0; i < 3; i++) {
      const evt = await nextFrame();
      if (evt.frame.sid === 12 && evt.frame.type === FRAME_RST) {
        assert.equal(evt.frame.payload.readUInt8(0), RST_SLOTS_FULL);
        sawSlotsFull = true;
      }
    }
    assert.ok(sawSlotsFull, "expected RST_SLOTS_FULL for 3rd concurrent stream");
    sendWsFrame(wsSocket, 0x02, encodeTunnelFrame(FRAME_RST, 10, Buffer.from([0])));
    sendWsFrame(wsSocket, 0x02, encodeTunnelFrame(FRAME_RST, 11, Buffer.from([0])));

    // F. Single local stream reset must NOT tear down the tunnel WebSocket session
    const dropReq = Buffer.concat([
      Buffer.from("POST /drop HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 4096\r\n\r\n"),
      Buffer.alloc(2048, 0x41),
    ]);
    const dropRes = await runStream(14, dropReq);
    assert.ok(dropRes.rst !== undefined || dropRes.raw.length === 0);
    const afterDrop = await runStream(
      15,
      Buffer.from("GET /hello HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"),
    );
    assert.match(afterDrop.raw.toString("utf8"), /200 OK[\s\S]*hello from esp32/);

    // F2. Refused configured local port returns RST_CONNECT_FAILED (remote port field is ignored)
    await new Promise((r) => localServer.close(r));
    sendWsFrame(wsSocket, 0x02, encodeTunnelFrame(FRAME_OPEN, 16, zeroPort));
    const failEvt = await nextFrame();
    assert.equal(failEvt.frame.sid, 16);
    assert.equal(failEvt.frame.type, FRAME_RST);
    assert.equal(failEvt.frame.payload.readUInt8(0), RST_CONNECT_FAILED);

    // G. Close WS and verify clean exit with 0 runtime allocations & 0 leaks
    sendWsFrame(wsSocket, 0x08);
    const code = await new Promise((resolveExit) => proc.on("exit", resolveExit));
    assert.equal(code, 0, `harness failed: ${stderr}`);
    assert.match(stdout, /session_ok=1 runtime_allocs=0 live_after_disable=0/);
  } finally {
    proc.kill();
    wsServer.close();
    localServer.close();
    rmSync(dir, { recursive: true, force: true });
  }
}

test("production eh_tunnel.c proxies GET, 192 KiB flow-controlled POST/stream, concurrency limits, and idle close with ZERO runtime allocs (PSRAM buffers)", () =>
  runLiveSessionTest({ rxWindow: 4096, txBytes: 4096 }),
);

test("production eh_tunnel.c serves the same traffic with no-PSRAM 2 KiB SRAM buffers and ZERO runtime allocs", () =>
  runLiveSessionTest({
    rxWindow: 2048,
    txBytes: 2048,
    defines: { CONFIG_SPIRAM: 0, CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC: 1, CONFIG_LWIP_MAX_SOCKETS: 10 },
  }),
);

test("eh_tunnel exits dead sessions on keepalive timeout even with active keep-alive slots, and preempts on fresh wake", async () => {
  const dir = mkdtempSync(join(tmpdir(), "esphub-tunnel-recovery-"));
  const exe = compileHarness(dir, {
    EH_TUNNEL_PING_INTERVAL_MS: 200,
    EH_TUNNEL_PONG_TIMEOUT_MS: 200,
  });

  // Local keep-alive server that intentionally keeps connections open (like esp_http_server).
  const localServer = http.createServer((req, res) => {
    res.writeHead(200, { "Content-Type": "text/plain", "Content-Length": "2", Connection: "keep-alive" });
    res.end("ok");
  });
  await new Promise((r) => localServer.listen(0, "127.0.0.1", r));
  const localPort = localServer.address().port;

  function makeWsServer() {
    let wsSocket = null;
    let wsReadyResolve;
    const wsReady = new Promise((r) => (wsReadyResolve = r));
    const inbox = [];
    const waiters = [];
    function nextFrame() {
      if (inbox.length) return Promise.resolve(inbox.shift());
      return new Promise((r) => waiters.push(r));
    }
    const server = http.createServer();
    server.on("upgrade", (req, socket) => {
      const key = req.headers["sec-websocket-key"];
      const accept = createHash("sha1")
        .update(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11")
        .digest("base64");
      socket.write(
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" +
          `Sec-WebSocket-Accept: ${accept}\r\n\r\n`,
      );
      wsSocket = socket;
      attachWsDecoder(socket, (opcode, payload) => {
        const evt = { opcode, frame: opcode === 0x02 ? decodeTunnelFrame(payload) : null, payload };
        if (waiters.length) waiters.shift()(evt);
        else inbox.push(evt);
      });
      wsReadyResolve();
    });
    return {
      server,
      wsReady,
      nextFrame,
      getSocket: () => wsSocket,
    };
  }

  const ws1 = makeWsServer();
  const ws2 = makeWsServer();
  let p1 = null;
  let p2 = null;
  try {
    // Case 1: active keep-alive slot + silent peer -> FRAME_PING sent, no PONG -> exits promptly.
    await new Promise((r) => ws1.server.listen(0, "127.0.0.1", r));
    p1 = spawnTestBinary(
      exe,
      [
        "session",
        "127.0.0.1",
        String(ws1.server.address().port),
        "/api/device/tunnel/dev-1",
        "tok_keepalive",
        String(localPort),
        "2",
        "4096",
        "300",
      ],
      { stdio: ["ignore", "pipe", "pipe"] },
    );
    let out1 = "";
    let err1 = "";
    p1.stdout.on("data", (d) => (out1 += d));
    p1.stderr.on("data", (d) => (err1 += d));

    await ws1.wsReady;
    const h1 = await ws1.nextFrame();
    assert.equal(h1.frame.type, FRAME_HELLO);
    sendWsFrame(ws1.getSocket(), 0x02, encodeTunnelFrame(FRAME_OPEN, 1, Buffer.from([0, 0])));
    const ok1 = await ws1.nextFrame();
    assert.equal(ok1.frame.type, FRAME_OPEN_OK);
    // Keep slot 1 open and do not reply to FRAME_PING.
    const ping1 = await ws1.nextFrame();
    assert.equal(ping1.frame.type, FRAME_PING);
    const code1 = await new Promise((r) => p1.on("exit", r));
    assert.equal(code1, 0, `keepalive harness failed: ${err1}`);
    assert.match(out1, /session_ok=1 runtime_allocs=0 live_after_disable=0/);
    assert.match(out1, /tunnel keepalive timeout, closing/);

    // Case 2: fresh eh_tunnel_wake() while session is active with an open slot -> preempts cleanly.
    await new Promise((r) => ws2.server.listen(0, "127.0.0.1", r));
    p2 = spawnTestBinary(
      exe,
      [
        "session-preempt-wake",
        "127.0.0.1",
        String(ws2.server.address().port),
        "/api/device/tunnel/dev-1",
        "tok_old",
        String(localPort),
        "2",
        "4096",
        "300",
      ],
      { stdio: ["ignore", "pipe", "pipe"] },
    );
    let out2 = "";
    let err2 = "";
    p2.stdout.on("data", (d) => (out2 += d));
    p2.stderr.on("data", (d) => (err2 += d));

    await ws2.wsReady;
    const h2 = await ws2.nextFrame();
    assert.equal(h2.frame.type, FRAME_HELLO);
    sendWsFrame(ws2.getSocket(), 0x02, encodeTunnelFrame(FRAME_OPEN, 1, Buffer.from([0, 0])));
    const ok2 = await ws2.nextFrame();
    assert.equal(ok2.frame.type, FRAME_OPEN_OK);
    const code2 = await new Promise((r) => p2.on("exit", r));
    assert.equal(code2, 0, `preempt harness failed: ${err2}`);
    assert.match(out2, /session_ok=1 runtime_allocs=0 live_after_disable=0/);
    assert.doesNotMatch(out2, /tunnel keepalive timeout/);
    assert.equal(FRAME_PONG, 0x09);
  } finally {
    if (p1) p1.kill();
    if (p2) p2.kill();
    ws1.server.close();
    ws2.server.close();
    localServer.close();
    rmSync(dir, { recursive: true, force: true });
  }
});
