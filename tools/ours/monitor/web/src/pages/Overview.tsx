import { ArrowRight, Boxes, ChevronDown, Cpu, Lock, MemoryStick, MessageSquare, Play, Shuffle, Terminal,
  Timer } from "lucide-react";
import { useId, useMemo, useState } from "react";
import { type Area, post, type Reading, type Run, type Runs, type Snapshot } from "../api.ts";
import { Dial } from "../charts/Dial.tsx";
import { LineChart, type Shade } from "../charts/LineChart.tsx";
import { Spark } from "../charts/Spark.tsx";
import { short, span } from "../lib/format.ts";
import { type Theme, useTween } from "../lib/hooks.ts";
import { ago, beforeAndDuring, last, mean, type Series } from "../lib/series.ts";
import { worst } from "../lib/steady.ts";
import { Card, Segmented, StateBadge, StateIcon } from "../ui/parts.tsx";

const MOST_DIALS = 8;
/** Points the server judges by: WINDOW in analysis.py. */
const JUDGED_BY = 5;

export function Overview({ snapshot, areas, runs, refreshRuns, theme }: {
  snapshot: Snapshot; areas: Area[]; runs: Runs | null; refreshRuns: () => void; theme: Theme;
}) {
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
      {runs && runs.programs.length > 0
        && <RunCard snapshot={snapshot} runs={runs} refresh={refreshRuns} theme={theme} />}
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

/** What the timeline can show; busy is of all CPUs and the rest are sums. */
function tracks(snapshot: Snapshot): { title: string; unit: string; values: Reading[] }[] {
  return [
    { title: "CPU 忙碌", unit: "%", values: snapshot.busy.map((row) => mean(row)) },
    ...snapshot.totals.map(({ title, values }) => ({ title, unit: "", values })),
  ];
}

const SECONDS = [5, 10, 30];

function RunCard({ snapshot, runs, refresh, theme }: {
  snapshot: Snapshot; runs: Runs; refresh: () => void; theme: Theme;
}) {
  const [picked, setPicked] = useState(runs.programs[0]!.name);
  const [seconds, setSeconds] = useState(10);
  const [shown, setShown] = useState("CPU 忙碌");
  const [refused, setRefused] = useState<string | null>(null);
  const group = useId();
  const run = runs.runs.at(-1) ?? null;
  const going = run !== null && run.ended === null;
  const all = useMemo(() => tracks(snapshot), [snapshot]);
  const track = all.find((one) => one.title === shown) ?? all[0]!;
  const times = useMemo(() => ago(snapshot.times), [snapshot]);
  const newest = snapshot.times.at(-1) ?? 0;
  const shades = useMemo(() => runs.runs
    .map((one): Shade => ({
      from: Math.max(one.began - newest, times[0] ?? 0),
      to: Math.min(0, (one.ended ?? newest) - newest), name: one.title,
    }))
    .filter((shade) => shade.to > (times[0] ?? 0)), [runs, newest, times]);
  const series = useMemo((): Series[] => [{ name: track.title, slot: 0, values: track.values }], [track]);

  const start = async () => {
    setRefused(null);
    try {
      await post<Runs>("/run", { program: picked, seconds });
      refresh();
    } catch (failure) {
      setRefused(failure instanceof Error ? failure.message : String(failure));
    }
  };

  return (
    <Card title="跑个程序看看" hint="给系统一点活干，对比运行时和平时有什么不同。">
      <div className="run">
        <div className="run-pick">
          {runs.programs.map((program) => (
            <label className="choice" key={program.name}>
              <input type="radio" name={group} checked={picked === program.name}
                onChange={() => setPicked(program.name)} />
              <span><strong>{program.title}</strong>{program.about}</span>
            </label>
          ))}
          <div className="run-go">
            <Segmented label="运行多久" value={seconds} onPick={setSeconds}
              options={SECONDS.map((value) => ({ value, label: `${value} 秒` }))} />
            <button className="primary" onClick={start} disabled={going || !runs.can_run}>
              {going ? <span className="spinner" /> : <Play size={16} fill="currentColor" />}
              {going ? "正在运行" : "运行"}
            </button>
          </div>
          {!runs.can_run && <p className="refused">这个模拟器没有可以输入命令的串口。</p>}
          {(refused ?? run?.error) && <p className="refused" role="alert">{refused ?? `没跑成：${run?.error}`}</p>}
        </div>
        <div className="run-show">
          <Segmented label="看哪条曲线" value={track.title} onPick={setShown}
            options={all.map((one) => ({ value: one.title, label: one.title }))} />
          <LineChart times={times} series={series} shades={shades} theme={theme} height={210}
            top={track.unit === "%" ? 100 : undefined} label={`${track.title}，最近 ${span(snapshot.history * snapshot.interval)}`}
            format={(value) => short(value) + track.unit} />
          {run && !run.error ? <Compared snapshot={snapshot} run={run} />
            : <p className="run-tip"><Terminal size={15} aria-hidden />点“运行”后，运行的那一段会在图上标出来，下面列出前后对比。</p>}
        </div>
      </div>
    </Card>
  );
}

function Compared({ snapshot, run }: { snapshot: Snapshot; run: Run }) {
  const rows = tracks(snapshot).map((track) =>
    ({ ...track, ...beforeAndDuring(snapshot.times, track.values, run, snapshot.interval) }));
  if (rows.every((row) => row.during === null)) {
    return <p className="run-tip">{run.ended === null ? `${run.title}刚开始，马上就有对比。`
      : `上一次运行“${run.title}”已经不在图上了。`}</p>;
  }
  return (
    <div className="compared">
      <p>运行“{run.title}”时，和之前比{run.times > 1 && `（一共跑了 ${short(run.times)} 遍）`}</p>
      <dl>
        {rows.map(({ title, unit, before, during }) => (
          <div key={title}>
            <dt>{title}</dt>
            <dd><span>{short(before)}{unit}</span><ArrowRight size={13} aria-label="变成" />
              <b>{short(during)}{unit}</b></dd>
          </div>
        ))}
      </dl>
    </div>
  );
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

