import { Boxes, ChevronDown, Cpu, Lock, MemoryStick, MessageSquare, Shuffle, Timer } from "lucide-react";
import type { Area, Reading, Snapshot } from "../api.ts";
import { Dial } from "../charts/Dial.tsx";
import { Spark } from "../charts/Spark.tsx";
import { short, span } from "../lib/format.ts";
import { useTween } from "../lib/hooks.ts";
import { last, mean } from "../lib/series.ts";
import { worst } from "../lib/steady.ts";
import { Card, StateBadge, StateIcon } from "../ui/parts.tsx";

const MOST_DIALS = 8;
/** Points the server judges by: WINDOW in analysis.py. */
const JUDGED_BY = 5;

export function Overview({ snapshot, areas }: { snapshot: Snapshot; areas: Area[] }) {
  return (
    <>
      <Verdict snapshot={snapshot} areas={areas} />
      <Card title="CPU 忙不忙" hint="圆弧越满，这个 CPU 越忙。下面是它现在在跑的线程。">
        <Cpus snapshot={snapshot} />
      </Card>
      <Card title="系统在做什么" hint={`全部 CPU 加起来，每秒多少次。曲线是最近 ${span(snapshot.history * snapshot.interval)}。`}>
        <div className="totals">
          {snapshot.totals.map((total) => (
            <div className="total" key={total.title}>
              <h3>{total.title}</h3>
              <Rate value={last(total.values)} />
              <Spark values={total.values} />
              <p>{total.meaning}</p>
            </div>
          ))}
        </div>
      </Card>
      <Card title="哪里可能慢" hint="逐个部分检查。点开看它是什么、什么时候算慢。">
        <ul className="areas">
          {areas.map((area) => <AreaRow key={area.key} area={area} snapshot={snapshot} />)}
        </ul>
      </Card>
    </>
  );
}

function Verdict({ snapshot, areas }: { snapshot: Snapshot; areas: Area[] }) {
  const state = worst(areas);
  const look = areas.filter((area) => area.state === "watch" || area.state === "bad");
  const busy = snapshot.busy.map((row) => mean(row));
  const window = span(JUDGED_BY * snapshot.interval);
  return (
    <section className={`verdict is-${state}`}>
      <Spark values={busy} top={100} className="verdict-wave" />
      <span className="verdict-icon"><StateIcon state={state} size={30} /></span>
      <div>
        <h1>{snapshot.health.headline}</h1>
        <p>
          {state === "unknown" ? "刚连上，几秒后就有结果"
            : look.length === 0 ? `最近 ${window} · 各部分都正常`
              : <>最近 {window} · 有 {look.length} 处值得看：{look.map((area, i) => (
                <span key={area.key}>{i > 0 && "、"}<a href={`#area-${area.key}`} onClick={(event) => {
                  event.preventDefault();
                  const row = document.getElementById(`area-${area.key}`) as HTMLDetailsElement | null;
                  if (row) row.open = true;
                  row?.scrollIntoView({ behavior: "smooth", block: "center" });
                }}>{area.title}</a></span>))}</>}
        </p>
      </div>
    </section>
  );
}

function Cpus({ snapshot }: { snapshot: Snapshot }) {
  // Over what the verdict is over, so that the dials and the list below agree.
  const judged = snapshot.busy.slice(-JUDGED_BY);
  const shares = Array.from({ length: snapshot.cpus }, (_, cpu) => mean(judged.map((row) => row[cpu])));
  const cpus = shares.map((share, cpu) => {
    const thread = snapshot.runtime.cpus.find((row) => row.cpu === cpu)?.thread;
    const running = thread && !thread.error && !thread.idle;
    return { cpu, share, active: Boolean(running), note: running ? thread.name || `线程 ${thread.tid}` : "空闲" };
  });
  if (cpus.length <= MOST_DIALS) {
    return (
      <div className="dials">
        {cpus.map(({ cpu, ...rest }) => <Dial key={cpu} label={`CPU ${cpu}`} {...rest} />)}
      </div>
    );
  }
  return (
    <div className="cells">
      {cpus.map(({ cpu, share, note }) => (
        <div className="cell" key={cpu} title={`CPU ${cpu}：${note}`}>
          <span>{cpu}</span><b>{share === null ? "—" : `${Math.round(share)}%`}</b>
          <i style={{ width: `${share ?? 0}%` }} />
        </div>
      ))}
    </div>
  );
}

function Rate({ value }: { value: Reading }) {
  const shown = useTween(value ?? 0);
  // Of whole events: a fraction only when they are rarer than one a second.
  return <p className="rate">{value === null ? "—" : short(value >= 1 ? Math.round(shown) : shown)}<small>/秒</small></p>;
}

const ICONS: Record<string, typeof Cpu> = {
  cpu: Cpu, schedule: Shuffle, memory: MemoryStick, cache: Boxes, locks: Lock, messages: MessageSquare, timer: Timer,
};

function AreaRow({ area, snapshot }: { area: Area; snapshot: Snapshot }) {
  const Icon = ICONS[area.key] ?? Cpu;
  const found = snapshot.findings.filter((finding) => area.findings.includes(finding.id));
  return (
    <li>
      <details id={`area-${area.key}`} className="area">
        <summary>
          <span className={`area-icon is-${area.state}`}><Icon size={18} aria-hidden /></span>
          <strong>{area.title}</strong>
          <span className="area-line">{area.line}</span>
          <StateBadge state={area.state} />
          <ChevronDown className="chevron" size={18} aria-hidden />
        </summary>
        <div className="area-more">
          <p>{area.meaning}</p>
          {found.map((finding) => (
            <div key={finding.id} className={`found is-${finding.kind}`}>
              <strong>{finding.title}</strong><span>{finding.detail}</span>
            </div>
          ))}
        </div>
      </details>
    </li>
  );
}

