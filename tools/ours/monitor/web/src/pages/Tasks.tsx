import { ChevronDown, Circle, CircleCheck, CircleDashed, CircleMinus, CircleSlash, CircleX,
  ListChecks, Pause, Unplug } from "lucide-react";
import type { ReactNode } from "react";
import type { Job, Kind, Pool, Stage, StageState, Tasks } from "../api.ts";
import { ago, took } from "../lib/format.ts";
import { headline, outcome, stageDetail } from "../lib/jobs.ts";
import { Card, Empty } from "../ui/parts.tsx";

export function TasksPage({ tasks, error, paused }: {
  tasks: Tasks | null; error: string | null; paused: boolean;
}) {
  const trouble = error && (
    <div className="notice" role="alert">
      <Unplug size={18} aria-hidden />
      <span><strong>读不到任务</strong>。看看 `./ours monitor` 还在不在运行。</span>
    </div>
  );
  if (!tasks) {
    return trouble || (paused
      ? <Empty icon={<Pause />} title="画面停住了">点右上角的按钮继续更新。</Empty>
      : <Empty icon={<span className="spinner" />} title="正在读任务" />);
  }
  return (
    <>
      {trouble}
      <Card title={headline(tasks)} hint="这台电脑上所有工作目录的构建和测试。每秒看一眼。" className="at-hand">
        <dl className="kinds">
          <Kinds title="正在做" kinds={tasks.active} />
          <Kinds title="还要做" kinds={tasks.ahead} />
        </dl>
        <div className="pools">
          {tasks.pools.map((pool) => <Slots key={pool.key} pool={pool} now={tasks.now} />)}
        </div>
      </Card>
      {tasks.running.length > 0 && (
        <Card title="在跑的任务">
          <ul className="jobs">
            {tasks.running.map((job) => <Running key={job.key} job={job} now={tasks.now} />)}
          </ul>
        </Card>
      )}
      <Card title="最近跑完" hint={tasks.recent.length > 0 && "最多 20 个。点一行看它的每一步。"}>
        {tasks.recent.length > 0 ? (
          <div className="ended">
            {tasks.recent.map((job) => <Over key={job.key} job={job} now={tasks.now} />)}
          </div>
        ) : (
          <Empty icon={<ListChecks />} title="还没有记录">
            跑一次 ./ours build、test、check 或 commit，就会出现在这里。
          </Empty>
        )}
      </Card>
    </>
  );
}

function Kinds({ title, kinds }: { title: string; kinds: Kind[] }) {
  return (
    <div>
      <dt>{title}</dt>
      <dd>
        {kinds.length === 0 && <span className="muted">没有</span>}
        {kinds.map((kind) => (
          <span className="kind" key={kind.title}>{kind.title}{kind.count > 1 && <b> × {kind.count}</b>}</span>
        ))}
      </dd>
    </div>
  );
}

function Slots({ pool, now }: { pool: Pool; now: number }) {
  const taken = pool.slots.filter((slot) => slot).length;
  return (
    <section>
      <h3>{pool.title}<span>用了 {taken} / {pool.slots.length}</span></h3>
      <ul className="slots">
        {pool.slots.map((slot, index) => (
          <li key={index} className={slot ? "is-taken" : ""}>
            {slot ? <Who {...slot} /> : "空闲"}
          </li>
        ))}
        {pool.waiting.map((one, index) => (
          <li key={`waiting-${index}`} className="is-waiting">
            <Who {...one} /><em>等了 {took(now - one.since)}</em>
          </li>
        ))}
      </ul>
    </section>
  );
}

function Who({ place, what }: { place: string; what: string | null }) {
  return (
    <span className="who" title={what ?? undefined}>
      <strong>{place}</strong>
      {what ? <code>{what}</code> : <span className="muted">这个命令没有留下记录</span>}
    </span>
  );
}

function Running({ job, now }: { job: Job; now: number }) {
  return (
    <li>
      <div className="job-head">
        <Who place={job.place} what={job.command} />
        {job.round && <span className="muted">第 {job.round[0]} / {job.round[1]} 遍</span>}
        <span className={job.waiting ? "job-time is-waiting" : "job-time"}>
          {job.waiting && job.since !== null
            ? `在等${job.waiting} · ${took(now - job.since)}` : took(now - job.started)}
        </span>
      </div>
      <Stages stages={job.stages} now={now} />
    </li>
  );
}

function Over({ job, now }: { job: Job; now: number }) {
  return (
    <details>
      <summary>
        <StageIcon state={job.state} />
        <Who place={job.place} what={job.command} />
        <span className={`job-outcome is-${job.state}`}>{outcome(job)}</span>
        <span className="job-time">{job.ended !== null && took(job.ended - job.started)}</span>
        <time dateTime={new Date(job.last * 1000).toISOString()}
          title={new Date(job.last * 1000).toLocaleString("zh-CN")}>{ago(now - job.last)}</time>
        <ChevronDown className="chevron" size={18} aria-hidden />
      </summary>
      <Stages stages={job.stages} now={now} />
    </details>
  );
}

const ICONS: Record<StageState, ReactNode> = {
  pending: <CircleDashed size={16} aria-hidden />,
  running: <span className="spinner" aria-hidden />,
  passed: <CircleCheck size={16} aria-hidden />,
  failed: <CircleX size={16} aria-hidden />,
  skipped: <CircleMinus size={16} aria-hidden />,
  interrupted: <CircleSlash size={16} aria-hidden />,
  unreached: <Circle size={16} aria-hidden />,
};

const WORDS: Record<StageState, string> = { pending: "还没开始", running: "在跑", passed: "通过",
  failed: "没通过", skipped: "跳过", interrupted: "中断", unreached: "没跑" };

function StageIcon({ state }: { state: StageState }) {
  return <span className={`stage-icon is-${state}`} role="img" aria-label={WORDS[state]}>{ICONS[state]}</span>;
}

function Stages({ stages, now }: { stages: Stage[]; now: number }) {
  return (
    <ol className="stages">
      {stages.map((stage, index) => (
        <li key={index} className={`is-${stage.state}`} title={stage.why ?? undefined}>
          <StageIcon state={stage.state} />
          <strong>{stage.title}</strong>
          {stage.note && <span>{stage.note}</span>}
          <span>{stageDetail(stage, now)}</span>
        </li>
      ))}
    </ol>
  );
}
