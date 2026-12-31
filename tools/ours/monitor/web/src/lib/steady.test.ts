import assert from "node:assert/strict";
import { test } from "node:test";
import type { Area, State } from "../api.ts";
import { CLEAR, type Held, steady, worst } from "./steady.ts";

const area = (state: State, line: string = state): Area =>
  ({ key: "locks", title: "锁", meaning: "", state, line, findings: state === "watch" ? ["f"] : [] });

function shown(states: State[]): State[] {
  let held: Map<string, Held> = new Map();
  return states.map((state) => {
    held = steady(held, [area(state)]);
    return held.get("locks")!.shown.state;
  });
}

test("one bad look does not raise an area, two in a row do", () => {
  assert.deepEqual(shown(["ok", "watch", "ok", "watch", "watch"]),
    ["ok", "ok", "ok", "ok", "watch"]);
});

test("a raised area clears after a while without it", () => {
  const states = shown(["watch", "watch", ...Array<State>(CLEAR).fill("ok")]);
  assert.deepEqual(states.slice(1), [...Array<State>(CLEAR).fill("watch"), "ok"]);
});

test("a held area keeps its findings and says the newest sentence", () => {
  let held = steady(steady(new Map(), [area("watch")]), [area("watch")]);
  held = steady(held, [area("ok", "没有线程在等锁")]);
  assert.deepEqual(held.get("locks")!.shown,
    { ...area("watch"), line: "没有线程在等锁" });
});

test("data that comes in replaces unknown at once", () => {
  assert.deepEqual(shown(["unknown", "ok"]), ["unknown", "ok"]);
});

test("the whole is as bad as its worst part, and unknown only when nothing is known", () => {
  assert.equal(worst([area("ok"), area("bad"), area("watch")]), "bad");
  assert.equal(worst([area("unknown"), area("ok")]), "ok");
  assert.equal(worst([area("unknown")]), "unknown");
});
