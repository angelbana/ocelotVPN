// @ts-check
"use strict";

const { createClient, fileResult, ScanError } = require("./virustotal.cjs");

async function review() {
  const key = process.env.VT_API_KEY;
  if (!key?.trim()) throw new ScanError("VirusTotal credentials are unavailable.");

  const hashes = [process.env.INSTALLER_SHA256 || ""];
  if (process.env.PREVIOUS_SHA256) hashes.push(process.env.PREVIOUS_SHA256);
  if (!hashes.every(hash => /^[a-f0-9]{64}$/i.test(hash)))
    throw new ScanError("Expected a SHA-256 digest for each installer.");

  const client = createClient({ key, maxRequests: 4 });
  for (const hash of new Set(hashes.map(value => value.toLowerCase()))) {
    const response = await client.request("https://www.virustotal.com/api/v3/files/" + hash);
    const report = fileResult(response, hash, client.now());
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
