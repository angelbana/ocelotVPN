// @ts-check
"use strict";

const { createClient, fileResult, analysisDate, ScanError } = require("./virustotal.cjs");
const api = "https://www.virustotal.com/api/v3";

/** @param {ReturnType<typeof createClient>} client @param {string} hash */
async function reanalyse(client, hash) {
  const submission = await client.request(api + "/files/" + hash + "/analyse", { method: "POST" });
  const id = submission?.data?.id;
  if (typeof id !== "string" || !/^[A-Za-z0-9_+=/-]{1,512}$/.test(id))
    throw new ScanError("Invalid analysis ID.");
  console.log("Requested reanalysis " + JSON.stringify({ sha256: hash, id }));
  for (;;) {
    const analysis = await client.request(api + "/analyses/" + encodeURIComponent(id),
      { minimumInterval: 30_000 });
    const data = analysis?.data;
    if (data?.id !== id || (analysis.meta?.file_info?.sha256 && analysis.meta.file_info.sha256 !== hash))
      throw new ScanError("Unexpected VirusTotal analysis.");
    if (data.attributes?.status === "completed") {
      if (analysis.meta?.file_info?.sha256 !== hash)
        throw new ScanError("Missing analysis SHA-256.");
      return Date.parse(analysisDate(data.attributes.date, client.now()));
    }
    if (!["queued", "in-progress"].includes(data.attributes?.status))
      throw new ScanError("Unexpected VirusTotal analysis status.");
  }
}

async function review() {
  const key = process.env.VT_API_KEY;
  if (!key?.trim()) throw new ScanError("VirusTotal credentials are unavailable.");

  const hashes = [process.env.INSTALLER_SHA256 || ""];
  if (process.env.PREVIOUS_SHA256) hashes.push(process.env.PREVIOUS_SHA256);
  if (!hashes.every(hash => /^[a-f0-9]{64}$/i.test(hash)))
    throw new ScanError("Expected a SHA-256 digest for each installer.");

  const refresh = process.env.REANALYSE === "true";
  const client = createClient({ key, maxRequests: refresh ? 32 : 4 });
  for (const hash of new Set(hashes.map(value => value.toLowerCase()))) {
    const url = api + "/files/" + hash;
    let response = await client.request(url);
    let report = fileResult(response, hash, client.now());
    if (refresh && hash === hashes[0].toLowerCase()) {
      if (!report) throw new ScanError("No previous analysis for this hash.");
      const earliest = await reanalyse(client, hash);
      do {
        response = await client.request(url, { minimumInterval: 30_000 });
        report = fileResult(response, hash, client.now());
      } while (!report || Date.parse(report.analysisDate) < earliest);
    }
    const results = response.data.attributes.last_analysis_results;
    if (!report || !results || typeof results !== "object")
      throw new ScanError("VirusTotal analysis or engine details are incomplete.");

    const detections = Object.entries(results)
      .filter(([, entry]) => ["malicious", "suspicious"].includes(entry.category))
      .map(([engine, { category, result, method, engine_update }]) =>
        ({ engine, category, result, method, engine_update }));
    /** @type {Record<string, number>} */
    const stats = report.stats;
    for (const category of ["malicious", "suspicious"]) {
      if (detections.filter(entry => entry.category === category).length !== stats[category])
        throw new ScanError("Engine verdicts do not match the report totals.");
    }

    console.log("Installer report " + JSON.stringify({ sha256: hash, ...report, detections }));
  }
}

review().catch(error => {
  console.error(error instanceof ScanError ? error.message : "Could not read the installer report.");
  process.exitCode = 1;
});
