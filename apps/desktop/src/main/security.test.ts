import { describe, expect, it } from "vitest";

import { secureWebPreferences } from "./security.js";

describe("secureWebPreferences", () => {
  const prefs = secureWebPreferences("/app/preload.cjs");

  it.each([
    ["contextIsolation", true],
    ["sandbox", true],
    ["nodeIntegration", false],
    ["nodeIntegrationInWorker", false],
    ["nodeIntegrationInSubFrames", false],
    ["webSecurity", true],
    ["allowRunningInsecureContent", false],
    ["experimentalFeatures", false],
  ] as const)("sets %s to %s", (key, expected) => {
    expect(prefs[key]).toBe(expected);
  });

  it("uses the given preload script", () => {
    expect(prefs.preload).toBe("/app/preload.cjs");
  });
});
