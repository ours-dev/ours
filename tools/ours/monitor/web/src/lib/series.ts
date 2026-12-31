import type { Reading, Run, Snapshot } from "../api.ts";

export interface Series {
  name: string;
  /** Which palette slot it wears: a CPU keeps its own whatever else is shown. */
  slot: number;
  values: Reading[];
}

export interface Metric {
  id: string;
  title: string;
  meaning: string;
  module: string;
  unit: string;
  derived: boolean;
  /** One value a second for the whole machine. */
  whole: Reading[];
  /** One for each CPU, empty for a metric of the machine. */
  cpus: Series[];
}

/** More lines than this cannot be told apart, by colour or at all. */
export const MOST_LINES = 8;

export function mean(values: readonly (Reading | undefined)[]): Reading {
  const known = values.filter((value): value is number => typeof value === "number");
  return known.length ? known.reduce((sum, value) => sum + value, 0) / known.length : null;
}

/** All CPUs' values as one. A CPU without one leaves a sum unknown. */
export function fold(values: readonly Reading[], how: "sum" | "max" | "min" | "mean"): Reading {
  if (how === "mean") return mean(values);
  if (!values.length || values.includes(null)) return null;
  const known = values as number[];
  if (how === "max") return Math.max(...known);
  if (how === "min") return Math.min(...known);
  return known.reduce((sum, value) => sum + value, 0);
}

export function perCpu(rows: readonly Reading[][]): Series[] {
  const cpus = rows[0]?.length ?? 0;
  if (cpus > MOST_LINES) {
    return [
      { name: "平均", slot: 0, values: rows.map((row) => mean(row)) },
      { name: "最高", slot: 1, values: rows.map((row) => fold(row.filter((v) => v !== null), "max")) },
    ];
  }
  return Array.from({ length: cpus }, (_, cpu) =>
    ({ name: `CPU ${cpu}`, slot: cpu, values: rows.map((row) => row[cpu] ?? null) }));
}

/** Everything the kernel offers, what is worked out from counters first. */
export function metrics(snapshot: Snapshot, unitOf: (name: string, rate: boolean) => string): Metric[] {
  const derived = snapshot.derived.map((metric, index): Metric => {
    const rows = snapshot.derived_points.map((point) => point[index] ?? []);
    return {
      id: metric.title, title: metric.label, meaning: metric.meaning, module: metric.module,
      unit: metric.unit, derived: true,
      whole: rows.map((row) => metric.per_cpu ? mean(row) : row[0] ?? null),
      cpus: metric.per_cpu ? perCpu(rows) : [],
    };
  });
  const counters = snapshot.counters.map((counter, index): Metric => {
    const rows = snapshot.points.map((point) => point[index] ?? []);
    return {
      id: counter.name, title: counter.title, meaning: counter.meaning, module: counter.module,
      unit: unitOf(counter.name, counter.rate), derived: false,
      whole: rows.map((row) => fold(row, counter.fold)),
      cpus: perCpu(rows),
    };
  });
  return [...derived, ...counters];
}

/** Whether nothing happened in all the time shown. */
export const quiet = (metric: Metric): boolean => metric.whole.every((value) => !value);

/** The newest known value, and how many seconds ago it was. */
export function latest(values: readonly Reading[], times: readonly number[]):
  { value: number; ago: number } | null {
  const at = values.findLastIndex((value) => value !== null);
  return at < 0 ? null : { value: values[at]!, ago: times.at(-1)! - times[at]! };
}

export const last = (values: readonly Reading[]): Reading => values.at(-1) ?? null;

/** The mean of |values| while |run| went on, and in as many seconds before it.
 * The points at both ends are left out: only part of what they count is the run. */
export function beforeAndDuring(times: readonly number[], values: readonly Reading[], run: Run,
  interval: number): { before: Reading; during: Reading } {
  const ended = run.ended ?? Infinity;
  const length = Math.min(ended, times.at(-1) ?? run.began) - run.began;
  const within = (from: number, to: number) =>
    mean(values.filter((_, i) => times[i]! - interval >= from && times[i]! <= to));
  return { before: within(run.began - Math.max(length, 5), run.began), during: within(run.began, ended) };
}

/** Seconds of |times| as the page shows them: back from the newest. */
export const ago = (times: readonly number[]): number[] => {
  const newest = times.at(-1) ?? 0;
  return times.map((at) => at - newest);
};
