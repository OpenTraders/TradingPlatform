import path from "node:path";
import { fileURLToPath } from "node:url";

import { app, BrowserWindow } from "electron";

import { secureWebPreferences } from "./security.js";

const here = path.dirname(fileURLToPath(import.meta.url));

const PAGE =
  "data:text/html;charset=utf-8," +
  encodeURIComponent(
    "<!doctype html><meta http-equiv=\"Content-Security-Policy\" content=\"default-src 'none'\">" +
      "<title>TradingPlatform</title><h1>TradingPlatform</h1><p>Pre-alpha</p>",
  );

function createWindow(): void {
  const win = new BrowserWindow({
    width: 800,
    height: 600,
    webPreferences: secureWebPreferences(path.join(here, "../preload/preload.cjs")),
  });
  // No pop-ups and no navigation away from the app page.
  win.webContents.setWindowOpenHandler(() => ({ action: "deny" }));
  win.webContents.on("will-navigate", (event) => {
    event.preventDefault();
  });
  void win.loadURL(PAGE);
}

app.on("window-all-closed", () => {
  if (process.platform !== "darwin") {
    app.quit();
  }
});

app.on("activate", () => {
  if (BrowserWindow.getAllWindows().length === 0) {
    createWindow();
  }
});

void app.whenReady().then(createWindow);
