// Run the same static files that Pages serves. No serial device or real wallet.
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { readFile } from "node:fs/promises";
import { chromium } from "playwright-core";

const data = async path => JSON.parse(await readFile("docs/" + path, "utf8"));
const release = await data("installer/release.json");
const demos = Object.keys((await data("sim/selftest-ends.json")).ends);
assert.ok(demos.length);
const server = spawn("python3", ["-u", "-m", "http.server", "0", "--bind", "127.0.0.1", "--directory", "docs"]);
let browser;
try {
  const base = await new Promise((resolve, reject) => {
    server.once("error", reject);
    server.once("exit", code => reject(new Error("HTTP server exited " + code)));
    server.stdout.on("data", chunk => {
      const port = /port (\d+)/.exec(chunk.toString());
      if (port) resolve("http://127.0.0.1:" + port[1] + "/");
    });
    server.stderr.on("data", chunk => { if (!chunk.toString().includes("GET /")) process.stderr.write(chunk); });
  });
  browser = await chromium.launch(process.env.CHROME_PATH
    ? { executablePath: process.env.CHROME_PATH } : { channel: "chrome" });
  const page = await browser.newPage({ reducedMotion: "reduce" });
  const errors = [];
  page.on("pageerror", error => errors.push(String(error)));
  page.on("response", r => { if (r.status() >= 400) errors.push(r.url()); });
  async function open(path) {
    await page.goto(base + path);
    await page.evaluate(async () => { await document.fonts.ready; });
    const overflow = await page.evaluate(() => document.documentElement.scrollWidth - innerWidth);
    assert.ok(overflow <= 1, path + " overflows by " + overflow + "px at " + page.viewportSize().width);
    for (const link of ["Home", "Guide", "Simulator", "Install"]) {
      assert.ok(await page.locator(".topnav").getByText(link, { exact: true }).isVisible(), link);
    }
  }
  for (const width of [320, 390, 768, 1280]) {
    await page.setViewportSize({ width, height: 844 });
    await open("");
    assert.ok(await page.getByText("Try the simulator", { exact: true }).isVisible());
    assert.ok(await page.locator("#locked-button").isDisabled());
    assert.equal(await page.locator('[name="board"]').count(), release.boards.length);
    if (width === 1280) {
      for (const board of release.boards) {
        await page.locator('[name="board"][value="' + board.id + '"]').check();
        await page.locator("#verify-light.ready").waitFor();
        assert.ok(await page.locator("#locked-button").isDisabled());
      }
    }
    await open("guide.html");
    assert.ok(await page.locator("#start").isVisible());
    assert.ok((await page.locator("h1").textContent()).includes(release.version));
    if (width <= 900) {
      assert.ok(await page.locator("#topics").isHidden());
      await page.locator(".browse").click();
    }
    await page.locator('#topics a[href="#hardware"]').click();
    await page.locator("#hardware .board-list").waitFor();
    assert.equal(await page.locator("#hardware .board-list li").count(), release.boards.length);
    if (width <= 900) assert.ok(await page.locator("#topics").isHidden());
    for (const id of ["firstboot", "roundtrip", "storage", "tour"]) {
      await open("guide.html#" + id);
      await page.locator("#" + id).waitFor();
    }
    await open("sim/index.html");
    await page.locator("#lang option").first().waitFor({ state: "attached" });
    assert.ok(await page.locator(".practice-warning").isVisible());
    assert.ok(await page.locator(".boot").evaluate(e => e.scrollWidth <= e.clientWidth + 1));
    console.log("Website layout and navigation passed at", width);
  }
  await page.locator("#start").click();
  await page.locator("#tag.is-live").waitFor();
  assert.ok(await page.locator(".practice-warning").isVisible());
  await open("guide.html?selftest#tour");
  await page.locator("#tour .th-note").filter({ hasText: "Self test done" }).waitFor({ timeout: 180000 });
  const results = await page.locator(".th-selftest figcaption").allTextContents();
  assert.deepEqual(results.sort(), demos.map(id => id + ": PASS").sort());
  assert.deepEqual(errors, []);
  console.log(results.join(", "));
} finally {
  server.kill();
  await browser?.close();
}
