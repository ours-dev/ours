import type { CaptureSummary, Program, Run } from "../api.ts";
import { short, took } from "./format.ts";

/** Fewer than this and a share is off by a tenth or more by chance alone. */
export const ENOUGH_SAMPLES = 100;

/** The capture, when it was taken after the last run ended. */
const later = (run: Run | undefined, capture: CaptureSummary | undefined): CaptureSummary | undefined =>
  capture && capture.ended > (run?.ended ?? run?.began ?? 0) ? capture : undefined;

/** The arguments a row starts with: those it last ran with, else the usual ones. */
export function argumentsOf(program: Program, run: Run | undefined, capture: CaptureSummary | undefined): string {
  const line = later(run, capture)?.line ?? run?.line;
  return line === undefined ? program.arguments : line.slice(program.name.length).trimStart();
}

export const lineOf = (program: Program, typed: string): string => `${program.name} ${typed}`.trim();

/** The programs under the title of their group, both in the order they came in. */
export const grouped = (programs: readonly Program[]): [string, Program[]][] =>
  [...Map.groupBy(programs, (program) => program.group)];

/** 0.43 秒, and whole seconds once those are what matters. */
export const lasted = (seconds: number): string =>
  seconds < 10 ? `${short(seconds)} 秒` : took(seconds);

/** What a program printed last, run by itself or sampled; |clean| when it is known
 * to have ended without an error, which the profiler does not say. */
export function printed(run: Run | undefined, capture: CaptureSummary | undefined):
  { output: string[]; error: string | null; clean: boolean } | null {
  const sampled = later(run, capture);
  if (sampled) return { output: sampled.output, error: null, clean: false };
  return run?.ended ? { output: run.output, error: run.error, clean: run.state === "passed" } : null;
}

/** What to know before believing the shares of a capture; null when nothing. */
export function caution(capture: CaptureSummary): string | null {
  if (capture.busy_samples === 0) return "一个干活的样本都没采到，它跑得太快了。换大一点的参数再试。";
  if (capture.busy_samples < ENOUGH_SAMPLES) {
    return `干活的样本只有 ${capture.busy_samples} 次，比例只能当参考。换大一点的参数会更准。`;
  }
  return capture.drop_rate_pct > 5
    ? `后面 ${short(capture.drop_rate_pct)}% 的样本没存下，这里主要是它前半段的情况。` : null;
}
