#!/usr/bin/env node
import { appendFileSync } from "node:fs";
import { resolve } from "node:path";
import { fileURLToPath } from "node:url";

export const TAG_PATTERN = /^v[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?$/;

export function isTargetRepo(repo) {
  if (!repo || repo.archived || !repo.name) return false;
  return repo.name === "esphub-bootloader" || repo.name.startsWith("awesome-");
}

export function selectTargetRepos(repos) {
  return repos
    .filter(isTargetRepo)
    .map((repo) => ({
      name: repo.name,
      defaultBranch: repo.default_branch || "main",
    }))
    .sort((a, b) => {
      if (a.name === "esphub-bootloader") return -1;
      if (b.name === "esphub-bootloader") return 1;
      return a.name.localeCompare(b.name);
    });
}

export function buildPrBody({ org, fromVersion, tag }) {
  return [
    `Updates \`sdk.version\` from \`${fromVersion}\` to \`${tag}\` ([esphub-sdk ${tag}](https://github.com/${org}/esphub-sdk/releases/tag/${tag})).`,
    "",
    "Automatically created and merged by `esphub-sdk` release propagation.",
    "",
  ].join("\n");
}

function nextLink(linkHeader) {
  if (!linkHeader) return null;
  for (const part of linkHeader.split(",")) {
    const match = /<([^>]+)>;\s*rel="next"/.exec(part.trim());
    if (match) return match[1];
  }
  return null;
}

const defaultSleep = (ms) => new Promise((r) => setTimeout(r, ms));

export function createGitHubClient({
  token,
  baseUrl = "https://api.github.com",
  fetchImpl = fetch,
  sleep = defaultSleep,
}) {
  async function request(pathOrUrl, { method = "GET", body, retries = 4 } = {}) {
    const url = pathOrUrl.startsWith("http")
      ? pathOrUrl
      : `${baseUrl}/${pathOrUrl.replace(/^\/+/, "")}`;

    for (let attempt = 0; attempt <= retries; attempt++) {
      const headers = {
        Accept: "application/vnd.github+json",
        Authorization: `Bearer ${token}`,
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "esphub-sdk-propagate",
      };
      if (body !== undefined) headers["Content-Type"] = "application/json";

      const res = await fetchImpl(url, {
        method,
        headers,
        body: body !== undefined ? JSON.stringify(body) : undefined,
      });

      const text = await res.text();
      let data = null;
      if (text) {
        try {
          data = JSON.parse(text);
        } catch {
          data = { message: text };
        }
      }

      const retryable =
        res.status === 429 ||
        res.status >= 500 ||
        (res.status === 403 && /rate limit|secondary/i.test(data?.message || ""));

      if (res.ok) {
        return { status: res.status, data, headers: res.headers };
      }

      if (retryable && attempt < retries) {
        const retryAfter = Number(res.headers?.get?.("retry-after") || 0);
        const delayMs = retryAfter > 0 ? retryAfter * 1000 : 1500 * (attempt + 1);
        await sleep(delayMs);
        continue;
      }

      const err = new Error(
        `GitHub API ${method} ${url} failed (${res.status}): ${data?.message || text || "unknown error"}`,
      );
      err.status = res.status;
      err.data = data;
      throw err;
    }
  }

  async function paginate(path) {
    const items = [];
    let next = path;
    while (next) {
      const res = await request(next);
      if (Array.isArray(res.data)) items.push(...res.data);
      next = nextLink(res.headers?.get?.("link"));
    }
    return items;
  }

  return { request, paginate };
}

export async function propagateRepo({
  client,
  org,
  repo,
  defaultBranch,
  tag,
  dryRun = false,
  sleep = defaultSleep,
}) {
  const branch = `chore/sdk-${tag}`;
  const result = {
    repo,
    defaultBranch,
    fromVersion: null,
    tag,
    status: "init",
    prNumber: null,
    prUrl: null,
    mergeSha: null,
    error: null,
  };

  try {
    let file;
    try {
      const res = await client.request(
        `repos/${org}/${repo}/contents/sdk.version?ref=${encodeURIComponent(defaultBranch)}`,
      );
      file = res.data;
    } catch (err) {
      if (err.status === 404) {
        result.status = "skipped_no_file";
        return result;
      }
      throw err;
    }

    const currentVersion = Buffer.from(file.content || "", "base64").toString("utf8").trim();
    result.fromVersion = currentVersion;

    if (currentVersion === tag) {
      result.status = "up_to_date";
      return result;
    }

    if (dryRun) {
      result.status = "dry_run";
      return result;
    }

    const refRes = await client.request(
      `repos/${org}/${repo}/git/ref/heads/${encodeURIComponent(defaultBranch)}`,
    );
    const baseSha = refRes.data.object.sha;

    const treeRes = await client.request(`repos/${org}/${repo}/git/trees`, {
      method: "POST",
      body: {
        base_tree: baseSha,
        tree: [
          {
            path: "sdk.version",
            mode: "100644",
            type: "blob",
            content: `${tag}\n`,
          },
        ],
      },
    });
    const commitRes = await client.request(`repos/${org}/${repo}/git/commits`, {
      method: "POST",
      body: {
        message: `chore: update EspHub SDK to ${tag}`,
        tree: treeRes.data.sha,
        parents: [baseSha],
      },
    });
    const commitSha = commitRes.data.sha;

    try {
      await client.request(`repos/${org}/${repo}/git/refs`, {
        method: "POST",
        body: { ref: `refs/heads/${branch}`, sha: commitSha },
      });
    } catch (err) {
      if (err.status === 422) {
        await client.request(`repos/${org}/${repo}/git/refs/heads/${encodeURIComponent(branch)}`, {
          method: "PATCH",
          body: { sha: commitSha, force: true },
        });
      } else {
        throw err;
      }
    }

    const existingPrs = await client.request(
      `repos/${org}/${repo}/pulls?state=open&head=${encodeURIComponent(`${org}:${branch}`)}`,
    );
    let pr = Array.isArray(existingPrs.data) && existingPrs.data.length > 0
      ? existingPrs.data[0]
      : null;

    if (!pr) {
      const created = await client.request(`repos/${org}/${repo}/pulls`, {
        method: "POST",
        body: {
          title: `chore: update EspHub SDK to ${tag}`,
          head: branch,
          base: defaultBranch,
          body: buildPrBody({ org, fromVersion: currentVersion, tag }),
        },
      });
      pr = created.data;
    }

    result.prNumber = pr.number;
    result.prUrl = pr.html_url;

    let merged = null;
    for (let attempt = 0; attempt < 4; attempt++) {
      try {
        const mergeRes = await client.request(
          `repos/${org}/${repo}/pulls/${pr.number}/merge`,
          {
            method: "PUT",
            body: { merge_method: "squash" },
          },
        );
        merged = mergeRes.data;
        break;
      } catch (err) {
        const retryableMerge = err.status === 405 || err.status === 409 || err.status === 422;
        if (retryableMerge && attempt < 3) {
          await sleep(2000 * (attempt + 1));
          continue;
        }
        throw err;
      }
    }

    if (!merged?.merged) {
      throw new Error(`PR #${pr.number} merge did not report merged=true`);
    }

    result.status = "merged";
    result.mergeSha = merged.sha || null;

    // Best-effort cleanup in case delete_branch_on_merge is disabled on a repo.
    try {
      await client.request(
        `repos/${org}/${repo}/git/refs/heads/${encodeURIComponent(branch)}`,
        { method: "DELETE", retries: 0 },
      );
    } catch {
      // Ignore 404/422 when GitHub already auto-deleted the merged branch.
    }
  } catch (err) {
    result.status = "failed";
    result.error = err.message;
  }

  return result;
}

export async function mapWithConcurrency(items, concurrency, fn) {
  const results = new Array(items.length);
  let index = 0;
  async function worker() {
    while (index < items.length) {
      const current = index++;
      results[current] = await fn(items[current], current);
    }
  }
  const workers = Array.from({ length: Math.min(concurrency, items.length) }, () => worker());
  await Promise.all(workers);
  return results;
}

export function renderSummary({ tag, dryRun, results }) {
  const counts = {
    merged: 0,
    dry_run: 0,
    up_to_date: 0,
    skipped_no_file: 0,
    failed: 0,
  };
  for (const r of results) {
    counts[r.status] = (counts[r.status] || 0) + 1;
  }

  const lines = [
    `## Propagate EspHub SDK \`${tag}\`${dryRun ? " (dry run)" : ""}`,
    "",
    `- Merged: **${counts.merged}**`,
    ...(dryRun ? [`- Would update: **${counts.dry_run}**`] : []),
    `- Already up-to-date: **${counts.up_to_date}**`,
    `- Skipped (no \`sdk.version\`): **${counts.skipped_no_file}**`,
    `- Failed: **${counts.failed}**`,
    "",
    "| Repository | Transition | Status | Details |",
    "|---|---|---|---|",
  ];

  for (const r of results) {
    const transition = r.fromVersion ? `\`${r.fromVersion}\` → \`${r.tag}\`` : "—";
    const details = r.prUrl
      ? `[#${r.prNumber}](${r.prUrl})${r.mergeSha ? ` (\`${r.mergeSha.slice(0, 7)}\`)` : ""}`
      : r.error || "—";
    lines.push(`| \`${r.repo}\` | ${transition} | ${r.status} | ${details} |`);
  }

  return lines.join("\n") + "\n";
}

export async function propagateAll({
  client,
  org = "esphub-ai",
  tag,
  dryRun = false,
  concurrency = 6,
  sleep = defaultSleep,
}) {
  if (!TAG_PATTERN.test(tag || "")) {
    throw new Error(`Invalid SDK release tag "${tag}". Expected format vX.Y.Z`);
  }

  // Ensure the tag actually exists on esphub-sdk before touching downstream repos.
  await client.request(`repos/${org}/esphub-sdk/git/ref/tags/${encodeURIComponent(tag)}`);

  const allRepos = await client.paginate(`orgs/${org}/repos?per_page=100`);
  const targets = selectTargetRepos(allRepos);

  const results = await mapWithConcurrency(targets, concurrency, (target) =>
    propagateRepo({
      client,
      org,
      repo: target.name,
      defaultBranch: target.defaultBranch,
      tag,
      dryRun,
      sleep,
    }),
  );

  return results;
}

async function main() {
  const token = process.env.GH_REPO_ADMIN_TOKEN || "";
  const org = process.env.ESPHUB_ORG || "esphub-ai";
  const tag = (process.env.SDK_TAG || "").trim();
  const dryRun = process.env.DRY_RUN === "true";

  if (!token) {
    console.error(
      `::error::Missing secret GH_REPO_ADMIN_TOKEN. Configure a Fine-grained PAT (Resource owner: ${org}, All repositories, Contents: Read and write, Pull requests: Read and write) in https://github.com/${org}/esphub-sdk/settings/secrets/actions`,
    );
    process.exit(1);
  }

  const client = createGitHubClient({ token });
  const results = await propagateAll({ client, org, tag, dryRun });
  const summary = renderSummary({ tag, dryRun, results });

  console.log(summary);
  if (process.env.GITHUB_STEP_SUMMARY) {
    appendFileSync(process.env.GITHUB_STEP_SUMMARY, summary);
  }

  const failed = results.filter((r) => r.status === "failed");
  if (failed.length > 0) {
    for (const f of failed) {
      console.error(`::error::Failed to update ${org}/${f.repo}: ${f.error}`);
    }
    process.exit(1);
  }
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  main().catch((err) => {
    console.error(`::error::${err.message}`);
    process.exit(1);
  });
}
