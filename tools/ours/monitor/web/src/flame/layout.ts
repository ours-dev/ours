import type { Frame } from "../api.ts";

export interface Cell {
  /** Where the frame is: the index at each level from the root, as "0.2.1". */
  path: string;
  frame: Frame;
  depth: number;
  /** Shares of the graph's width. */
  left: number;
  width: number;
  /** Above the frame looked into, and so drawn full width. */
  above: boolean;
}

export const ROOT = "";
const child = (path: string, index: number) => path === ROOT ? String(index) : `${path}.${index}`;

/** The frames wide enough to see, with the one at |focus| across the whole width. */
export function layout(root: Frame, focus: string, least: number): Cell[] {
  const cells: Cell[] = [];
  const steps = focus === ROOT ? [] : focus.split(".").map(Number);

  let frame = root;
  let path = ROOT;
  steps.forEach((step, depth) => {
    const next = frame.children[step];
    if (!next) return;
    cells.push({ path, frame, depth, left: 0, width: 1, above: true });
    frame = next;
    path = child(path, step);
  });

  const place = (at: Frame, where: string, depth: number, left: number, width: number) => {
    cells.push({ path: where, frame: at, depth, left, width, above: false });
    let edge = left;
    at.children.forEach((next, index) => {
      const share = at.value ? width * next.value / at.value : 0;
      if (share >= least) place(next, child(where, index), depth + 1, edge, share);
      edge += share;
    });
  };
  place(frame, path, path === ROOT ? 0 : path.split(".").length, 0, 1);
  return cells;
}

/** The tree without what idle CPUs did, or null when they did all of it. */
export function withoutIdle(frame: Frame): Frame | null {
  if (frame.group === "idle") return null;
  const children = frame.children.map(withoutIdle).filter((kept) => kept !== null);
  const value = frame.self + children.reduce((sum, kept) => sum + kept.value, 0);
  return value ? { ...frame, value, children } : null;
}

/** Samples in frames whose name has |text|, each stack once. */
export function matched(frame: Frame, text: string): number {
  if (hits(frame, text)) return frame.value;
  return frame.children.reduce((sum, next) => sum + matched(next, text), 0);
}

export const hits = (frame: Frame, text: string): boolean =>
  text !== "" && frame.name.toLowerCase().includes(text.toLowerCase());
