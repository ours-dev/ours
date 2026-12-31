import assert from "node:assert/strict";
import { test } from "node:test";
import type { Frame } from "../api.ts";
import { hits, layout, matched, ROOT, withoutIdle } from "./layout.ts";

const frame = (name: string, self: number, children: Frame[] = [], group = "kernel"): Frame => ({
  name, short: name, self, group, children,
  value: self + children.reduce((sum, next) => sum + next.value, 0),
});

const tree = frame("all", 0, [
  frame("run", 10, [frame("read", 30), frame("write", 20, [frame("copy", 20)])]),
  frame("idle", 20, [], "idle"),
]);
const seen = (focus: string, least = 0) =>
  layout(tree, focus, least).map((cell) => [cell.path, cell.frame.name, cell.depth, cell.left, cell.width]);

test("each frame is as wide as its share and starts where the one before it ended", () => {
  assert.deepEqual(seen(ROOT), [
    ["", "all", 0, 0, 1],
    ["0", "run", 1, 0, 0.8],
    ["0.0", "read", 2, 0, 0.3],
    ["0.1", "write", 2, 0.3, 0.4],
    ["0.1.0", "copy", 3, 0.3, 0.2],
    ["1", "idle", 1, 0.8, 0.2],
  ]);
});

test("the frame looked into fills the width, under all that called it", () => {
  assert.deepEqual(seen("0.1"), [
    ["", "all", 0, 0, 1], ["0", "run", 1, 0, 1], ["0.1", "write", 2, 0, 1], ["0.1.0", "copy", 3, 0, 0.5],
  ]);
  assert.deepEqual(layout(tree, "0.1", 0).map((cell) => cell.above), [true, true, false, false]);
});

test("a frame too narrow to see is left out and still takes its room", () => {
  assert.deepEqual(seen(ROOT, 0.25).map((cell) => cell[1]), ["all", "run", "read", "write"]);
});

test("without idle, what is above it shrinks by as much", () => {
  const busy = withoutIdle(tree)!;
  assert.equal(busy.value, 80);
  assert.deepEqual(busy.children.map((next) => next.name), ["run"]);
  assert.equal(withoutIdle(frame("all", 0, [frame("halt", 5, [], "idle")])), null);
});

test("a search counts a stack once however often the name is in it", () => {
  const twice = frame("all", 0, [frame("lock_a", 1, [frame("lock_b", 4)]), frame("x", 5)]);
  assert.equal(matched(twice, "LOCK"), 5);
  assert.equal(matched(twice, ""), 0);
  assert.equal(hits(frame("Mutex::lock", 1), "mutex"), true);
});
