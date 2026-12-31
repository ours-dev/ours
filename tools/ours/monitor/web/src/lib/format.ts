import type { Reading } from "../api.ts";

export const NONE = "—";

/** Three digits that matter; 12,900 as 1.29万. */
export function short(value: Reading | undefined): string {
  if (value === null || value === undefined || !Number.isFinite(value)) return NONE;
  const size = Math.abs(value);
  if (size >= 1e8) return `${digits(value / 1e8)}亿`;
  if (size >= 1e4) return `${digits(value / 1e4)}万`;
  return digits(value);
}

function digits(value: number): string {
  const size = Math.abs(value);
  if (size === 0) return "0";
  if (size >= 1000) return Math.round(value).toLocaleString("en-US");
  if (size >= 100) return value.toFixed(0);
  if (size >= 10) return trimmed(value.toFixed(1));
  if (size >= 0.01) return trimmed(value.toFixed(2));
  return "<0.01";
}

function trimmed(text: string): string {
  return text.includes(".") ? text.replace(/\.?0+$/, "") : text;
}

/** A value in |unit|, with nanoseconds and bytes put in a unit that fits. */
export function withUnit(value: Reading | undefined, unit: string): string {
  if (value === null || value === undefined) return NONE;
  if (unit === "ns") return duration(value);
  if (unit === "B") return bytes(value);
  if (unit === "%") return `${short(value)}%`;
  return unit ? `${short(value)} ${unit}` : short(value);
}

export function duration(ns: number): string {
  if (ns >= 1e9) return `${short(ns / 1e9)} s`;
  if (ns >= 1e6) return `${short(ns / 1e6)} ms`;
  if (ns >= 1e3) return `${short(ns / 1e3)} µs`;
  return `${short(ns)} ns`;
}

export function bytes(count: number): string {
  if (count >= 2 ** 30) return `${short(count / 2 ** 30)} GiB`;
  if (count >= 2 ** 20) return `${short(count / 2 ** 20)} MiB`;
  if (count >= 2 ** 10) return `${short(count / 2 ** 10)} KiB`;
  return `${short(count)} B`;
}

/** A length of time in words: 45 秒, 2 分钟. */
export const span = (seconds: number): string =>
  seconds < 90 ? `${Math.round(seconds)} 秒` : `${short(seconds / 60)} 分钟`;

/** How long something took, to the second: 45 秒, 3 分 05 秒, 1 小时 02 分. */
export function took(seconds: number): string {
  const whole = Math.max(0, Math.round(seconds));
  if (whole < 60) return `${whole} 秒`;
  const two = (part: number) => String(part).padStart(2, "0");
  return whole < 3600 ? `${Math.floor(whole / 60)} 分 ${two(whole % 60)} 秒`
    : `${Math.floor(whole / 3600)} 小时 ${two(Math.floor(whole / 60) % 60)} 分`;
}

export function ago(seconds: number): string {
  if (seconds < 60) return "刚刚";
  if (seconds < 3600) return `${Math.floor(seconds / 60)} 分钟前`;
  if (seconds < 86400) return `${Math.floor(seconds / 3600)} 小时前`;
  return `${Math.floor(seconds / 86400)} 天前`;
}

export const pages = (frames: number): string => bytes(frames * 4096);

/** The unit a counter's own values are in, by the end of its name. */
export function unitOf(name: string, rate: boolean): string {
  if (name.endsWith("_ns")) return rate ? "ns/秒" : "ns";
  if (name.endsWith(".bytes")) return rate ? "B/秒" : "B";
  return rate ? "次/秒" : "";
}

/** A counter's value: 28 ms/秒, 1.3 KiB/秒, 540 次/秒. */
export function counted(value: Reading | undefined, unit: string): string {
  if (value === null || value === undefined) return NONE;
  if (unit === "ns/秒") return `${duration(value)}/秒`;
  if (unit === "B/秒") return `${bytes(value)}/秒`;
  return withUnit(value, unit);
}
