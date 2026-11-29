import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";

// The setup hotspot page is a C string literal; browsers skip a <script> that is not closed.
function setupPage() {
  const source = readFileSync("src/eh_softap.c", "utf8");
  const body = /static const char page\[\] =([\s\S]*?);\n/.exec(source)[1];
  return [...body.matchAll(/"((?:[^"\\]|\\.)*)"/g)]
    .map(([, part]) => JSON.parse(`"${part.replace(/\\'/g, "'")}"`))
    .join("");
}

test("setup hotspot page closes its script and the script parses", () => {
  const page = setupPage();
  const scripts = [...page.matchAll(/<script>([\s\S]*?)<\/script>/g)];
  assert.equal(scripts.length, 1);
  assert.ok(page.trimEnd().endsWith("</script>"));
  assert.doesNotThrow(() => new Function(scripts[0][1]));
  for (const op of ["wifi.scan", "wifi.join", "wifi.status", "app.start"]) assert.ok(scripts[0][1].includes(op));
});
