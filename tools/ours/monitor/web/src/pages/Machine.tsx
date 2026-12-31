import { useMemo, useState } from "react";
import type { CpuRow, MemoryNode, Reading, Snapshot, State, Zone } from "../api.ts";
import { Spark } from "../charts/Spark.tsx";
import { pages, short, unitOf } from "../lib/format.ts";
import { last, metrics } from "../lib/series.ts";
import { Card, Empty, StateBadge } from "../ui/parts.tsx";
import { Unplug } from "lucide-react";

export function Machine({ snapshot }: { snapshot: Snapshot }) {
  const { runtime } = snapshot;
  const [picked, setPicked] = useState(0);
  if (!runtime.available) {
    return (
      <Card>
        <Empty icon={<Unplug />} title="读不到线程和内存的细节">
          {runtime.reason ?? "这个内核没有留下调试信息。"}
        </Empty>
      </Card>
    );
  }
  const row = runtime.cpus.find((cpu) => cpu.cpu === picked) ?? runtime.cpus[0];
  return (
    <>
      <Card title="每个 CPU 在干什么" hint="每秒看一眼。点一个 CPU，下面列出它和线程的全部细节。">
        <div className="cpus">
          {runtime.cpus.map((cpu) => (
            <CpuCard key={cpu.cpu} row={cpu} busy={snapshot.busy.map((shares) => shares[cpu.cpu] ?? null)}
              picked={cpu === row} onPick={() => setPicked(cpu.cpu)} />
          ))}
        </div>
        {row && <CpuFacts row={row} />}
      </Card>
      <Memory nodes={runtime.nodes} />
      <Living snapshot={snapshot} />
    </>
  );
}

const DISCIPLINES: Record<string, string> = { Normal: "公平分配", Fair: "公平分配", Deadline: "限期完成" };

const waiting = (row: CpuRow): number => Math.max(0, row.runnable - (row.thread && !row.thread.idle ? 1 : 0));
const alarms = (row: CpuRow): string[] => row.thread?.alarms ?? [];

function CpuCard({ row, busy, picked, onPick }: {
  row: CpuRow; busy: Reading[]; picked: boolean; onPick: () => void;
}) {
  const { thread } = row;
  const running = thread && !thread.idle;
  const share = last(busy);
  const queue = waiting(row);
  return (
    <button className="cpu" aria-pressed={picked} onClick={onPick}>
      <span className="cpu-head">
        CPU {row.cpu}
        <em className={!row.online ? "" : alarms(row).length ? "is-alarm" : running ? "is-running" : ""}>
          {!row.online ? "没启动" : alarms(row).length ? "数据异常" : running ? "运行中" : "空闲"}
        </em>
      </span>
      <strong title={thread?.name}>{running ? thread.name || `线程 ${thread.tid}` : "没有线程在跑"}</strong>
      <Spark values={busy} top={100} />
      <span className="cpu-foot">
        <span>忙碌 <b>{share === null ? "—" : `${Math.round(share)}%`}</b></span>
        <span className={queue ? "is-queue" : ""}>排队 <b>{queue}</b></span>
      </span>
    </button>
  );
}

function CpuFacts({ row }: { row: CpuRow }) {
  const { thread } = row;
  const facts: [string, string][] = thread && !thread.error ? [
    ["线程", `${thread.name || "（没有名字）"}，编号 ${thread.tid}`],
    ["类型", thread.idle ? "空闲线程：没事做时跑它" : thread.kernel ? "内核线程" : "用户程序的线程"],
    ["调度方式", `${DISCIPLINES[thread.discipline] ?? thread.discipline}，权重 ${short(thread.weight)}`],
    ["在排队的线程", String(waiting(row))],
    ["内核栈", thread.stack_used === null ? `共 ${pages(thread.stack_size / 4096)}（运行中，量不出用了多少）`
      : `用了 ${pages(thread.stack_used / 4096)}，共 ${pages(thread.stack_size / 4096)}`],
    ["运行队列的锁", row.rqlock === "free" ? "没人拿着" : `被 ${row.rqlock} 拿着`],
  ] : [["线程", thread?.error ?? "没有读到"]];
  // Field names as in the kernel, for whoever goes on to read its code.
  const raw = [...Object.entries(row), ...Object.entries(thread ?? {}).map(([key, value]) =>
    [`thread.${key}`, value] as const)].filter(([, value]) => value === null || typeof value !== "object"
      || (Array.isArray(value) && value.length > 0));
  return (
    <div className="facts">
      <h3>CPU {row.cpu}</h3>
      {[...row.notes, ...alarms(row)].map((note) => <p className="refused" key={note}>{note}</p>)}
      <dl>
        {facts.map(([name, value]) => <div key={name}><dt>{name}</dt><dd>{value}</dd></div>)}
      </dl>
      <details>
        <summary>看内核里的原始字段</summary>
        <p>名字和内核代码里的一样。fair_queued 目前只增不减，是已知的内核问题（T-0005），别当成排队的线程数。</p>
        <dl className="raw">
          {raw.map(([name, value]) => (
            <div key={name}><dt>{name}</dt><dd>{Array.isArray(value) ? value.join("、") : String(value ?? "—")}</dd></div>
          ))}
        </dl>
      </details>
    </div>
  );
}

const ZONES: Record<string, string> = {
  Dma: "最前面的 16 MiB，留给只认低地址的老设备",
  Dma32: "4 GiB 以下，留给只认 32 位地址的设备",
  Normal: "普通内存",
  Movable: "里面的页可以搬走，方便凑出大块",
};
const ZONE_STATES: Record<Zone["status"], State> = { ok: "ok", low: "watch", min: "bad" };

function Memory({ nodes }: { nodes: MemoryNode[] }) {
  const zones = nodes.flatMap((node) => node.zones.filter((zone) => zone.present_frames > 0)
    .map((zone) => ({ ...zone, nid: node.nid })));
  const sum = (field: "present_frames" | "used_frames" | "free_frames") =>
    zones.reduce((total, zone) => total + zone[field], 0);
  const [present, used, free] = [sum("present_frames"), sum("used_frames"), sum("free_frames")];
  const parts = [
    { name: "用掉的", frames: used, color: "var(--series-1)" },
    { name: "内核开机时留下的", frames: Math.max(0, present - used - free), color: "var(--series-2)" },
    { name: "空闲", frames: free, color: "var(--track)" },
  ];
  return (
    <Card title="物理内存" hint={`一共 ${pages(present)}，现在空闲 ${pages(free)}。`}>
      <div className="parts" role="img" aria-label={parts.map((part) => `${part.name} ${pages(part.frames)}`).join("，")}>
        {parts.filter((part) => part.frames > 0).map((part) => (
          <i key={part.name} title={`${part.name}：${pages(part.frames)}`}
            style={{ flexGrow: part.frames, background: part.color }} />
        ))}
      </div>
      <ul className="legend is-dots">
        {parts.map((part) => (
          <li key={part.name}><i style={{ background: part.color }} />{part.name} <b>{pages(part.frames)}</b></li>
        ))}
      </ul>
      <h3 className="sub">按区域看</h3>
      <p className="muted">内核把内存按地址分成几个区域。竖线是警戒线：空闲部分缩到竖线右边，内核就要开始省着用了。</p>
      <ul className="zones">
        {zones.map((zone) => (
          <li key={`${zone.nid}-${zone.type}`}>
            <div>
              <strong>{zone.type}{nodes.length > 1 && ` · 节点 ${zone.nid}`}</strong>
              <span>{ZONES[zone.type] ?? ""}</span>
            </div>
            <div className="zone-bar" title={`警戒线 ${pages(zone.watermark_low)}，最低线 ${pages(zone.watermark_min)}`}>
              <i style={{ width: `${100 * (1 - zone.free_frames / zone.present_frames)}%` }} />
              <s style={{ right: `${100 * zone.watermark_low / zone.present_frames}%` }} />
            </div>
            <span className="zone-free">空闲 {pages(zone.free_frames)} / {pages(zone.present_frames)}</span>
            <StateBadge state={ZONE_STATES[zone.status]} />
          </li>
        ))}
      </ul>
    </Card>
  );
}

const LIVING = ["存活进程", "存活线程对象", "存活 VMO", "存活 VMA"];

function Living({ snapshot }: { snapshot: Snapshot }) {
  const living = useMemo(() => {
    const all = metrics(snapshot, unitOf);
    return LIVING.map((title) => all.find((metric) => metric.id === title)).filter((metric) => metric !== undefined);
  }, [snapshot]);
  if (!living.length) return null;
  return (
    <Card title="内核里现在有多少东西" hint="程序跑完以后应该回到原来的数。一直往上涨，多半是有人用完没还。">
      <div className="totals">
        {living.map((metric) => (
          <div className="total" key={metric.id}>
            <h3>{metric.title}</h3>
            <p className="rate">{short(last(metric.whole))}<small>个</small></p>
            <Spark values={metric.whole} />
            <p>{metric.meaning}</p>
          </div>
        ))}
      </div>
    </Card>
  );
}
