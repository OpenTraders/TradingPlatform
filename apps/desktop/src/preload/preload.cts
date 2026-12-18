// Sandboxed preload scripts must be CommonJS, hence the .cts extension (compiles to preload.cjs).
import { contextBridge } from "electron";

contextBridge.exposeInMainWorld("tradingPlatform", { version: "0.1.0" });
