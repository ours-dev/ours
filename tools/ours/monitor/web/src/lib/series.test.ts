import assert from "node:assert/strict";
import { test } from "node:test";
import type { Run, Snapshot } from "../api.ts";
import { ago, beforeAndDuring, fold, latest, mean, metrics, perCpu, quiet } from "./series.ts";

const run = (began: number, ended: number | null): Run =>
  ({ program: "p", title: "p", seconds: 3, began, ended, times: 1, error: null });

test("a sum over CPUs is unknown while one of them is", () => {
  assert.equal(fold([1, 2, 3], "sum"), 6);
  assert.equal(fold([1, null, 3], "sum"), null);
  assert.equal(fold([], "sum"), null);
  assert.equal(fold([4, 9], "max"), 9);
});

test("a mean is of the values that are known", () => {
  assert.equal(mean([1, null, 3]), 2);
  assert.equal(mean([null]), null);
});

test("up to eight CPUs have a line each, and more than that a mean and a highest", () => {
  assert.deepEqual(perCpu([[1, 2], [3, null]]).map((s) => [s.name, s.slot, s.values]),
    [["CPU 0", 0, [1, 3]], ["CPU 1", 1, [2, null]]]);
  const many = perCpu([[0, 1, 2, 3, 4, 5, 6, 7, 8]]);
  assert.deepEqual(many.map((s) => [s.name, s.values]), [["平均", [4]], ["最高", [8]]]);
});

test("metrics worked out from counters come before the counters", () => {
  const snapshot = {
    derived: [{ title: "命中率", label: "直接拿到的", module: "内存", unit: "%", per_cpu: true, meaning: "" },
      { title: "存活进程", label: "进程", module: "对象", unit: "个", per_cpu: false, meaning: "" }],
    derived_points: [[[50, null], [7]]],
    counters: [{ name: "a.b", module: "内存", rate: true, fold: "sum", title: "甲", meaning: "" }],
    points: [[[2, 3]]],
  } as unknown as Snapshot;
  const all = metrics(snapshot, () => "次/秒");
  assert.deepEqual(all.map((m) => [m.title, m.derived, m.whole, m.cpus.length]),
    [["直接拿到的", true, [50], 2], ["进程", true, [7], 0], ["甲", false, [5], 2]]);
});

test("the newest known value says how old it is", () => {
  assert.deepEqual(latest([5, 7, null, null], [10, 12, 14, 16]), { value: 7, ago: 4 });
  assert.deepEqual(latest([1, 0], [10, 12]), { value: 0, ago: 0 });
  assert.equal(latest([null], [10]), null);
});

test("a metric with only zeroes and gaps is quiet", () => {
  const metric = { whole: [0, null, 0] } as never;
  assert.equal(quiet(metric), true);
  assert.equal(quiet({ whole: [0, 1] } as never), false);
});

test("a run is compared with as long before it, without the points it only partly fills", () => {
  const times = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10];
  const values = [1, 1, 1, 1, 1, 1, 50, 90, 90, 40, 1];
  assert.deepEqual(beforeAndDuring(times, values, run(5.5, 8.5), 1), { before: 1, during: 90 });
});

test("a run that has not ended is compared up to now", () => {
  assert.deepEqual(beforeAndDuring([0, 1, 2, 3], [2, 2, 8, 8], run(1, null), 1),
    { before: 2, during: 8 });
});

test("times count back from the newest", () => {
  assert.deepEqual(ago([100, 101.5, 103]), [-3, -1.5, 0]);
  assert.deepEqual(ago([]), []);
});
