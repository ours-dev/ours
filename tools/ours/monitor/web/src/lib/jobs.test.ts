import assert from "node:assert/strict";
import { test } from "node:test";
import type { Job, Stage, Tasks } from "../api.ts";
import { ago, took } from "./format.ts";
import { headline, outcome, stageDetail } from "./jobs.ts";

const stage = (more: Partial<Stage>): Stage => ({ name: "ktest", title: "内核测试", state: "passed",
  note: "", why: null, passed: null, failed: null, began: 100, ended: 130, ...more });
const job = (more: Partial<Job>): Job => ({ key: "1", command: "test", place: "a", state: "running",
  started: 100, ended: null, last: 100, round: null, waiting: null, since: null, stages: [], ...more });
const tasks = (running: Job[], queued: number): Tasks =>
  ({ now: 200, queued, pools: [], running, recent: [], active: [], ahead: [] });

test("a job that waits is counted as waiting, not as running", () => {
  assert.equal(headline(tasks([], 0)), "没有任务在跑");
  assert.equal(headline(tasks([job({}), job({ waiting: "构建名额" })], 1)), "1 个任务在跑，1 个在排队");
  assert.equal(headline(tasks([job({ waiting: "构建名额" })], 1)), "1 个在排队");
});

test("a command that keeps no record still counts in the queue", () => {
  assert.equal(headline(tasks([], 2)), "2 个在排队");
});

test("a stage says its time and its tests", () => {
  assert.equal(stageDetail(stage({}), 200), "30 秒");
  assert.equal(stageDetail(stage({ passed: 252, failed: 0 }), 200), "252 个 · 30 秒");
  assert.equal(stageDetail(stage({ state: "failed", passed: 250, failed: 2 }), 200), "2 个没过 · 30 秒");
  assert.equal(stageDetail(stage({ state: "failed" }), 200), "没过 · 30 秒");
  assert.equal(stageDetail(stage({ state: "running", ended: null }), 200), "1 分 40 秒");
  assert.equal(stageDetail(stage({ state: "pending", began: null, ended: null }), 200), "");
});

test("a job that is over says which stage ended it", () => {
  assert.equal(outcome(job({ state: "passed" })), "通过");
  assert.equal(outcome(job({ state: "failed", stages: [stage({}),
    stage({ state: "failed", title: "构建" })] })), "没通过：构建");
  assert.equal(outcome(job({ state: "interrupted", stages: [stage({ state: "interrupted" })] })),
    "中断：内核测试");
  assert.equal(outcome(job({ state: "interrupted" })), "中断");
});

test("times are to the second, and short", () => {
  assert.deepEqual([4.4, 59.6, 185, 3720].map(took), ["4 秒", "1 分 00 秒", "3 分 05 秒", "1 小时 02 分"]);
  assert.deepEqual([5, 61, 7300, 200000].map(ago), ["刚刚", "1 分钟前", "2 小时前", "2 天前"]);
});
