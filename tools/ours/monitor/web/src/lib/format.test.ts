import assert from "node:assert/strict";
import { test } from "node:test";
import { counted, duration, pages, short, span, unitOf, withUnit } from "./format.ts";

test("a number keeps three digits that matter", () => {
  assert.deepEqual([0, 0.004, 0.5, 3.14159, 42, 42.36, 420.4, 4200, 12900, 3.2e8].map(short),
    ["0", "<0.01", "0.5", "3.14", "42", "42.4", "420", "4,200", "1.29万", "3.2亿"]);
});

test("ten and a hundred keep their zeroes", () => {
  assert.deepEqual([10, 100, 1000, 100000].map(short), ["10", "100", "1,000", "10万"]);
});

test("no value is a dash and not a zero", () => {
  assert.equal(short(null), "—");
  assert.equal(withUnit(undefined, "%"), "—");
  assert.equal(counted(null, "次/秒"), "—");
});

test("time, bytes and pages take the unit that fits", () => {
  assert.equal(duration(1_500), "1.5 µs");
  assert.equal(duration(28_038_000), "28 ms");
  assert.equal(withUnit(2048, "B"), "2 KiB");
  assert.equal(pages(25600), "100 MiB");
});

test("a length of time is in seconds up to a minute and a half", () => {
  assert.deepEqual([5, 60, 120, 600].map(span), ["5 秒", "60 秒", "2 分钟", "10 分钟"]);
});

test("a counter's unit is read off its name", () => {
  assert.equal(counted(28_038_000, unitOf("schedule.steal_ns", true)), "28 ms/秒");
  assert.equal(counted(120, unitOf("syscall.calls", true)), "120 次/秒");
  assert.equal(counted(1_781_000, unitOf("schedule.steal_max_ns", false)), "1.78 ms");
  assert.equal(counted(3, unitOf("sync.spinlock.num_held", false)), "3");
});
