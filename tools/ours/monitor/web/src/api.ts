// What `./ours monitor` serves. The server decides what is worth a look
// (`findings`, `health`); the page only shows it.

export type State = "ok" | "watch" | "bad" | "unknown";

/** A value that could not be worked out for that second. */
export type Reading = number | null;

export interface Counter {
  name: string;
  module: string;
  rate: boolean;
  fold: "sum" | "max" | "min";
  title: string;
  meaning: string;
}

export interface Derived {
  title: string;
  /** What a reader who does not know the kernel's words for it is shown. */
  label: string;
  module: string;
  unit: string;
  per_cpu: boolean;
  meaning: string;
}

export interface Total {
  title: string;
  meaning: string;
  values: Reading[];
}

export interface Finding {
  id: string;
  kind: "error" | "utilization" | "saturation";
  title: string;
  detail: string;
}

export interface Area {
  key: string;
  title: string;
  meaning: string;
  state: State;
  line: string;
  findings: string[];
}

export interface Thread {
  name: string;
  tid: number;
  state: string;
  flags: string[];
  idle: boolean;
  kernel: boolean;
  discipline: string;
  weight: number;
  last_cpu: number | null;
  stack_size: number;
  /** Not known while the thread runs. */
  stack_used: number | null;
  alarms: string[];
  error?: string;
  [field: string]: unknown;
}

export interface CpuRow {
  cpu: number;
  online: boolean;
  runnable: number;
  queued: number;
  fair_load: number;
  deadline_util: number;
  rqlock: string;
  notes: string[];
  thread: Thread | null;
  [field: string]: unknown;
}

export interface Zone {
  type: string;
  present_frames: number;
  free_frames: number;
  used_frames: number;
  reserved_frames: number;
  watermark_min: number;
  watermark_low: number;
  watermark_high: number;
  status: "ok" | "low" | "min";
}

export interface MemoryNode {
  nid: number;
  cpu_mask: number[];
  zones: Zone[];
}

export interface Snapshot {
  name: string | null;
  cpus: number;
  interval: number;
  history: number;
  error: string | null;
  counters: Counter[];
  derived: Derived[];
  times: number[];
  points: Reading[][][];
  derived_points: Reading[][][];
  busy: Reading[][];
  totals: Total[];
  runtime: { available: boolean; reason: string | null; cpus: CpuRow[]; nodes: MemoryNode[] };
  analytics: {
    memory: Record<string, Reading | Reading[]>;
    objects: { live: Record<string, Reading> };
  };
  findings: Finding[];
  health: { state: State; headline: string; areas: Area[] };
}

export interface Program {
  name: string;
  /** What is typed at the guest's shell for it. */
  line: string;
  title: string;
  about: string;
}

/** Began and ended by the same clock as Snapshot.times. */
export interface Run {
  program: string;
  title: string;
  seconds: number;
  began: number;
  ended: number | null;
  times: number;
  error: string | null;
}

export interface Runs {
  can_run: boolean;
  max_seconds: number;
  programs: Program[];
  runs: Run[];
}

export interface Frame {
  name: string;
  short: string;
  value: number;
  self: number;
  group: string;
  children: Frame[];
}

export interface HotFunction {
  name: string;
  short: string;
  group: string;
  self: number;
  self_pct: number;
  total: number;
  total_pct: number;
}

export interface CaptureSummary {
  id: string;
  created_at: string;
  source: string;
  label: string;
  total_samples: number;
  active_compute_pct: number;
  drop_rate_pct: number;
}

export interface Capture extends Omit<CaptureSummary, "drop_rate_pct"> {
  kernel_samples: number;
  user_samples: number;
  subsystem_breakdown: { group: string; samples: number; pct: number }[];
  meta: { dropped: number; unmatched: number; drop_rate_pct: number };
  tree: Frame;
  top_self: HotFunction[];
  top_total: HotFunction[];
}

export interface Profile {
  state: "idle" | "capturing" | "folding" | "ready" | "error";
  message: string;
  error: string | null;
  elapsed: number | null;
  can_capture: boolean;
  has_log: boolean;
  has_prof_fold: boolean;
  active_id: string | null;
  history: CaptureSummary[];
  active: Capture | null;
}

export type StageState =
  "pending" | "running" | "passed" | "failed" | "skipped" | "interrupted" | "unreached";

/** Times are seconds by the clock of Tasks.now. */
export interface Stage {
  name: string;
  title: string;
  state: StageState;
  /** A name to tell it from another of its kind: a profile, a sanitizer. */
  note: string;
  /** Why it was skipped. */
  why: string | null;
  /** How many tests did which, for a stage that counts them. */
  passed: number | null;
  failed: number | null;
  began: number | null;
  ended: number | null;
}

/** One `./ours` command. */
export interface Job {
  key: string;
  command: string;
  /** The checkout it runs in. */
  place: string;
  state: "running" | "passed" | "failed" | "interrupted";
  started: number;
  /** Not known of a command that was killed. */
  ended: number | null;
  last: number;
  /** Which run of how many, with --repeat. */
  round: [number, number] | null;
  /** The slots it waits for, and since when. */
  waiting: string | null;
  since: number | null;
  stages: Stage[];
}

export interface Pool {
  key: string;
  title: string;
  /** null for a free one; |what| is null for a command that keeps no record. */
  slots: ({ place: string; what: string | null } | null)[];
  waiting: { place: string; what: string | null; since: number }[];
}

export interface Kind {
  title: string;
  count: number;
}

export interface Tasks {
  now: number;
  queued: number;
  pools: Pool[];
  running: Job[];
  recent: Job[];
  /** The kinds of stages that run, and those the running jobs still have to do. */
  active: Kind[];
  ahead: Kind[];
}

export async function get<T>(path: string, signal?: AbortSignal): Promise<T> {
  const answer = await fetch(path, { signal, cache: "no-store" });
  if (!answer.ok) throw new Error(`${path}: ${answer.status}`);
  return await answer.json() as T;
}

/** Throws what the server said was wrong. */
export async function post<T>(path: string, body: unknown): Promise<T> {
  const answer = await fetch(path, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body),
  });
  const said = await answer.json() as T & { error?: string | null };
  if (!answer.ok) throw new Error(said.error ?? `${path}: ${answer.status}`);
  return said;
}
