import type { Job, Stage, Tasks } from "../api.ts";
import { took } from "./format.ts";

/** What this machine is at, in one line. */
export function headline(tasks: Tasks): string {
  const { running, queued } = tasks;
  if (!running.length && !queued) return "没有任务在跑";
  const waiting = running.filter((job) => job.waiting).length;
  const parts = [];
  if (running.length > waiting) parts.push(`${running.length - waiting} 个任务在跑`);
  if (queued) parts.push(`${queued} 个在排队`);
  return parts.join("，");
}

/** The words beside a stage's title. */
export function stageDetail(stage: Stage, now: number): string {
  const time = stage.began === null ? "" : took((stage.ended ?? now) - stage.began);
  switch (stage.state) {
    case "pending": return "";
    case "running": return time;
    case "passed": return stage.passed === null ? time : `${stage.passed} 个 · ${time}`;
    case "failed": return stage.failed ? `${stage.failed} 个没过 · ${time}` : `没过 · ${time}`;
    case "skipped": return "跳过";
    case "interrupted": return "中断";
    case "unreached": return "没跑";
  }
}

/** Why a job that is over ended the way it did. */
export function outcome(job: Job): string {
  if (job.state === "passed") return "通过";
  const cause = job.stages.filter((stage) =>
    stage.state === (job.state === "failed" ? "failed" : "interrupted")).map((stage) => stage.title);
  const where = cause.length ? `：${cause.join("、")}` : "";
  return job.state === "failed" ? `没通过${where}` : `中断${where}`;
}
