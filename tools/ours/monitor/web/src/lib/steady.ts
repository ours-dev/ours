import type { Area, State } from "../api.ts";

const WORSE: Record<State, number> = { unknown: 0, ok: 0, watch: 1, bad: 2 };

/** Snapshots an area must be worse in before it shows, and better before it clears. */
export const RAISE = 2;
export const CLEAR = 5;

export interface Held {
  shown: Area;
  /** Snapshots in a row that disagreed with what is shown. */
  against: number;
}

/** Areas that do not flicker: some of what they are judged by is one look at a
 * run queue, true for an instant only. The sentence is always the newest. */
export function steady(held: ReadonlyMap<string, Held>, areas: readonly Area[]): Map<string, Held> {
  return new Map(areas.map((area) => {
    const before = held.get(area.key);
    if (!before) {
      const quiet = WORSE[area.state] > 0 ? { ...area, state: "ok" as const, findings: [] } : area;
      return [area.key, { shown: quiet, against: quiet === area ? 0 : 1 }];
    }
    const change = WORSE[area.state] - WORSE[before.shown.state];
    const against = change === 0 ? 0 : before.against + 1;
    if (change === 0 || against >= (change > 0 ? RAISE : CLEAR)) {
      return [area.key, { shown: area, against: 0 }];
    }
    return [area.key, {
      shown: { ...area, state: before.shown.state, findings: before.shown.findings }, against }];
  }));
}

export function worst(areas: readonly Area[]): State {
  if (areas.every((area) => area.state === "unknown")) return "unknown";
  return areas.reduce<State>((state, area) =>
    WORSE[area.state] > WORSE[state] ? area.state : state, "ok");
}
