import assert from "node:assert/strict";
import { test } from "node:test";
import type { CaptureSummary, Program, Run } from "../api.ts";
import { argumentsOf, caution, grouped, lasted, lineOf, printed } from "./programs.ts";

const program = (name: string, group = "工具", given = "-c a /b"): Program =>
  ({ name, arguments: given, group, about: "", period_us: 1000 });
const run = (line: string): Run =>
  ({ line, state: "passed", began: 0, ended: 1, error: null, output: [] });
const capture = (busy_samples: number, drop_rate_pct = 0) =>
  ({ busy_samples, drop_rate_pct }) as CaptureSummary;

test("a row starts with the arguments it last ran with, even when there were none", () => {
  assert.equal(argumentsOf(program("grep"), undefined, undefined), "-c a /b");
  assert.equal(argumentsOf(program("grep"), run("grep -r x /boot"), undefined), "-r x /boot");
  assert.equal(argumentsOf(program("grep"), run("grep"), undefined), "");
  const sampled = (ended: number) => ({ line: "grep y /c", ended }) as CaptureSummary;
  assert.equal(argumentsOf(program("grep"), run("grep x /b"), sampled(9)), "y /c");
  assert.equal(argumentsOf(program("grep"), run("grep x /b"), sampled(0.5)), "x /b");
});

test("a line has no space after a program without arguments", () => {
  assert.equal(lineOf(program("grep"), " -r x "), "grep  -r x");
  assert.equal(lineOf(program("grep"), ""), "grep");
});

test("groups and their programs keep their order", () => {
  const all = [program("dd", "工具"), program("spin", "负载"), program("cp", "工具")];
  assert.deepEqual(grouped(all).map(([group, some]) => [group, some.map((one) => one.name)]),
    [["工具", ["dd", "cp"]], ["负载", ["spin"]]]);
});

test("a short run is told to the hundredth and a long one to the second", () => {
  assert.equal(lasted(0.4321), "0.43 秒");
  assert.equal(lasted(12.4), "12 秒");
  assert.equal(lasted(75), "1 分 15 秒");
});

test("the words of the later one are shown, and only a run tells that it went well", () => {
  const ran = { ...run("cp a b"), ended: 10, output: ["ran"] };
  const sampled = (ended: number) => ({ ended, output: ["sampled"] }) as CaptureSummary;
  assert.deepEqual(printed(ran, sampled(5)), { output: ["ran"], error: null, clean: true });
  assert.deepEqual(printed(ran, sampled(12)), { output: ["sampled"], error: null, clean: false });
  assert.deepEqual(printed(undefined, sampled(12))!.output, ["sampled"]);
  assert.equal(printed({ ...ran, state: "running", ended: null }, undefined), null);
});

test("few samples and lost ones are said, and good ones are not", () => {
  assert.match(caution(capture(0))!, /没采到/);
  assert.match(caution(capture(40, 50))!, /只有 40 次/);
  assert.match(caution(capture(900, 30))!, /30%/);
  assert.equal(caution(capture(900, 3)), null);
});
