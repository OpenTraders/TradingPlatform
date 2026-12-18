import type { WebPreferences } from "electron";

/**
 * Security baseline for every BrowserWindow (spec REQ-501): renderer is sandboxed and
 * context-isolated, has no Node.js access and cannot load insecure content.
 */
export function secureWebPreferences(preloadPath: string): WebPreferences {
  return {
    contextIsolation: true,
    sandbox: true,
    nodeIntegration: false,
    nodeIntegrationInWorker: false,
    nodeIntegrationInSubFrames: false,
    webSecurity: true,
    allowRunningInsecureContent: false,
    experimentalFeatures: false,
    preload: preloadPath,
  };
}
