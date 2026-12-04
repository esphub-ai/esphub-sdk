import assert from "node:assert/strict";
import test from "node:test";
import {
  buildPrBody,
  createGitHubClient,
  propagateAll,
  propagateRepo,
  renderSummary,
  selectTargetRepos,
} from "../.github/scripts/propagate-sdk.mjs";

const noSleep = async () => {};

function makeFakeFetch(routes) {
  const calls = [];
  const fetchImpl = async (url, init = {}) => {
    const method = init.method || "GET";
    const parsed = new URL(url);
    const key = `${method} ${parsed.pathname}${parsed.search}`;
    const body = init.body ? JSON.parse(init.body) : undefined;
    calls.push({ method, path: `${parsed.pathname}${parsed.search}`, body });

    const handler = routes[key];
    if (!handler) {
      return new Response(JSON.stringify({ message: `Unmocked ${key}` }), {
        status: 404,
        headers: { "content-type": "application/json" },
      });
    }
    const out = typeof handler === "function" ? handler({ body, calls }) : handler;
    return new Response(
      out.body !== undefined ? JSON.stringify(out.body) : "",
      {
        status: out.status ?? 200,
        headers: {
          "content-type": "application/json",
          ...(out.headers || {}),
        },
      },
    );
  };
  return { fetchImpl, calls };
}

test("selectTargetRepos picks esphub-bootloader first and active awesome-* repos sorted", () => {
  const selected = selectTargetRepos([
    { name: "esphub", archived: false, default_branch: "main" },
    { name: "esphub-sdk", archived: false, default_branch: "main" },
    { name: "awesome-waveshare-lcd", archived: false, default_branch: "main" },
    { name: "awesome-archived-board", archived: true, default_branch: "main" },
    { name: "esphub-bootloader", archived: false, default_branch: "main" },
    { name: "awesome-adafruit-feather", archived: false, default_branch: "master" },
  ]);
  assert.deepEqual(selected, [
    { name: "esphub-bootloader", defaultBranch: "main" },
    { name: "awesome-adafruit-feather", defaultBranch: "master" },
    { name: "awesome-waveshare-lcd", defaultBranch: "main" },
  ]);
});

test("propagateRepo skips missing sdk.version and already up-to-date repos", async () => {
  const { fetchImpl } = makeFakeFetch({
    "GET /repos/esphub-ai/awesome-bootstrap/contents/sdk.version?ref=main": {
      status: 404,
      body: { message: "Not Found" },
    },
    "GET /repos/esphub-ai/awesome-m5stack-atom/contents/sdk.version?ref=main": {
      status: 200,
      body: {
        sha: "file-sha-1",
        content: Buffer.from("v9.5.2\n").toString("base64"),
      },
    },
  });
  const client = createGitHubClient({ token: "test", fetchImpl, sleep: noSleep });

  const skipped = await propagateRepo({
    client,
    org: "esphub-ai",
    repo: "awesome-bootstrap",
    defaultBranch: "main",
    tag: "v9.5.2",
    sleep: noSleep,
  });
  assert.equal(skipped.status, "skipped_no_file");

  const upToDate = await propagateRepo({
    client,
    org: "esphub-ai",
    repo: "awesome-m5stack-atom",
    defaultBranch: "main",
    tag: "v9.5.2",
    sleep: noSleep,
  });
  assert.equal(upToDate.status, "up_to_date");
  assert.equal(upToDate.fromVersion, "v9.5.2");
});

test("propagateRepo creates branch, updates sdk.version, opens PR, retries transient 405, and squash-merges", async () => {
  let mergeAttempts = 0;
  const { fetchImpl, calls } = makeFakeFetch({
    "GET /repos/esphub-ai/esphub-bootloader/contents/sdk.version?ref=main": {
      status: 200,
      body: {
        sha: "old-file-sha",
        content: Buffer.from("v9.5.1\n").toString("base64"),
      },
    },
    "GET /repos/esphub-ai/esphub-bootloader/git/ref/heads/main": {
      status: 200,
      body: { object: { sha: "base-commit-sha" } },
    },
    "POST /repos/esphub-ai/esphub-bootloader/git/trees": ({ body }) => {
      assert.equal(body.base_tree, "base-commit-sha");
      assert.deepEqual(body.tree, [
        { path: "sdk.version", mode: "100644", type: "blob", content: "v10.0.0\n" },
      ]);
      return { status: 201, body: { sha: "new-tree-sha" } };
    },
    "POST /repos/esphub-ai/esphub-bootloader/git/commits": ({ body }) => {
      assert.equal(body.tree, "new-tree-sha");
      assert.deepEqual(body.parents, ["base-commit-sha"]);
      return { status: 201, body: { sha: "new-commit-sha" } };
    },
    "POST /repos/esphub-ai/esphub-bootloader/git/refs": ({ body }) => {
      assert.equal(body.ref, "refs/heads/chore/sdk-v10.0.0");
      assert.equal(body.sha, "new-commit-sha");
      return { status: 201, body: { ref: "refs/heads/chore/sdk-v10.0.0" } };
    },
    "GET /repos/esphub-ai/esphub-bootloader/pulls?state=open&head=esphub-ai%3Achore%2Fsdk-v10.0.0": {
      status: 200,
      body: [],
    },
    "POST /repos/esphub-ai/esphub-bootloader/pulls": ({ body }) => {
      assert.equal(body.title, "chore: update EspHub SDK to v10.0.0");
      assert.equal(body.head, "chore/sdk-v10.0.0");
      assert.equal(body.base, "main");
      assert.equal(
        body.body,
        buildPrBody({ org: "esphub-ai", fromVersion: "v9.5.1", tag: "v10.0.0" }),
      );
      return {
        status: 201,
        body: { number: 15, html_url: "https://github.com/esphub-ai/esphub-bootloader/pull/15" },
      };
    },
    "PUT /repos/esphub-ai/esphub-bootloader/pulls/15/merge": ({ body }) => {
      assert.equal(body.merge_method, "squash");
      mergeAttempts++;
      if (mergeAttempts === 1) {
        return { status: 405, body: { message: "Pull Request is not mergeable" } };
      }
      return { status: 200, body: { merged: true, sha: "merged-sha-1234567" } };
    },
    "DELETE /repos/esphub-ai/esphub-bootloader/git/refs/heads/chore%2Fsdk-v10.0.0": {
      status: 422,
      body: { message: "Reference does not exist" },
    },
  });

  const client = createGitHubClient({ token: "test", fetchImpl, sleep: noSleep });
  const res = await propagateRepo({
    client,
    org: "esphub-ai",
    repo: "esphub-bootloader",
    defaultBranch: "main",
    tag: "v10.0.0",
    sleep: noSleep,
  });

  assert.equal(res.status, "merged");
  assert.equal(res.prNumber, 15);
  assert.equal(res.mergeSha, "merged-sha-1234567");
  assert.equal(mergeAttempts, 2);
  assert.ok(calls.some((c) => c.method === "PUT" && c.path.endsWith("/pulls/15/merge")));
});

test("propagateAll validates tag, paginates org repos, and supports dryRun", async () => {
  const { fetchImpl } = makeFakeFetch({
    "GET /repos/esphub-ai/esphub-sdk/git/ref/tags/v9.5.2": {
      status: 200,
      body: { ref: "refs/tags/v9.5.2" },
    },
    "GET /orgs/esphub-ai/repos?per_page=100": {
      status: 200,
      headers: {
        link: '<https://api.github.com/orgs/esphub-ai/repos?per_page=100&page=2>; rel="next"',
      },
      body: [{ name: "esphub-bootloader", archived: false, default_branch: "main" }],
    },
    "GET /orgs/esphub-ai/repos?per_page=100&page=2": {
      status: 200,
      body: [{ name: "awesome-m5stack-atom", archived: false, default_branch: "main" }],
    },
    "GET /repos/esphub-ai/esphub-bootloader/contents/sdk.version?ref=main": {
      status: 200,
      body: { sha: "s1", content: Buffer.from("v9.5.1\n").toString("base64") },
    },
    "GET /repos/esphub-ai/awesome-m5stack-atom/contents/sdk.version?ref=main": {
      status: 200,
      body: { sha: "s2", content: Buffer.from("v9.5.2\n").toString("base64") },
    },
  });

  const client = createGitHubClient({ token: "test", fetchImpl, sleep: noSleep });
  const results = await propagateAll({
    client,
    org: "esphub-ai",
    tag: "v9.5.2",
    dryRun: true,
    sleep: noSleep,
  });

  assert.deepEqual(
    results.map((r) => [r.repo, r.status]),
    [
      ["esphub-bootloader", "dry_run"],
      ["awesome-m5stack-atom", "up_to_date"],
    ],
  );
  const summary = renderSummary({ tag: "v9.5.2", dryRun: true, results });
  assert.match(summary, /Would update: \*\*1\*\*/);
  assert.match(summary, /Already up-to-date: \*\*1\*\*/);

  await assert.rejects(
    () => propagateAll({ client, org: "esphub-ai", tag: "bad-tag", dryRun: true, sleep: noSleep }),
    /Invalid SDK release tag/,
  );
});
