import { Search, X } from "lucide-react";
import { useEffect, useId, useMemo, useRef, useState } from "react";
import type { Reading, Snapshot } from "../api.ts";
import { Legend, LineChart } from "../charts/LineChart.tsx";
import { Spark } from "../charts/Spark.tsx";
import { counted, NONE, span, unitOf } from "../lib/format.ts";
import type { Theme } from "../lib/hooks.ts";
import { ago, last, latest, mean, type Metric, metrics, quiet, type Series } from "../lib/series.ts";
import { Card, Empty, Segmented } from "../ui/parts.tsx";

const ALL = "全部";

export function Metrics({ snapshot, theme }: { snapshot: Snapshot; theme: Theme }) {
  const [module, setModule] = useState(ALL);
  const [text, setText] = useState("");
  const [open, setOpen] = useState<string | null>(null);
  const every = useMemo(() => metrics(snapshot, unitOf), [snapshot]);
  const modules = [ALL, ...new Set(every.map((metric) => metric.module))];
  const wanted = text.trim().toLowerCase();
  const found = every.filter((metric) => (module === ALL || metric.module === module)
    && (!wanted || `${metric.title} ${metric.id} ${metric.meaning}`.toLowerCase().includes(wanted)));
  const derived = found.filter((metric) => metric.derived && !quiet(metric));
  const counters = found.filter((metric) => !metric.derived && !quiet(metric));
  const still = found.filter(quiet);
  const shown = every.find((metric) => metric.id === open);

  return (
    <>
      <div className="filters">
        <Segmented label="哪一部分" value={modules.includes(module) ? module : ALL} onPick={setModule}
          options={modules.map((one) => ({ value: one, label: one }))} />
        <label className="search">
          <Search size={16} aria-hidden />
          <input type="search" placeholder="搜名字或说明，比如：锁" value={text}
            onChange={(event) => setText(event.target.value)} aria-label="搜索指标" />
        </label>
      </div>
      {!found.length && <Card><Empty icon={<Search />} title="没有这样的指标">换个词，或者选“全部”。</Empty></Card>}
      <Group title="算好的指标" hint="由几个计数算出来的比例和时间，先看这些。点开看每个 CPU。" all={derived} times={snapshot.times} onOpen={setOpen} />
      <Group title="原始计数" hint="内核自己数的数，这里换算成了每秒多少。" all={counters} times={snapshot.times} onOpen={setOpen} />
      {still.length > 0 && (
        <details className="card still" open={wanted !== ""}>
          <summary><h2>最近 {span(snapshot.history * snapshot.interval)}没有动静的 {still.length} 项</h2></summary>
          <ul>
            {still.map((metric) => (
              <li key={metric.id}><button onClick={() => setOpen(metric.id)}>
                <strong>{metric.title}</strong><span>{metric.meaning}</span></button></li>
            ))}
          </ul>
        </details>
      )}
      {shown && <Detail metric={shown} snapshot={snapshot} theme={theme} onClose={() => setOpen(null)} />}
    </>
  );
}

function Group({ title, hint, all, times, onOpen }: {
  title: string; hint: string; all: Metric[]; times: number[]; onOpen: (id: string) => void;
}) {
  if (!all.length) return null;
  return (
    <Card title={title} hint={hint}>
      <div className="metrics">
        {all.map((metric) => (
          <button className="metric" key={metric.id} onClick={() => onOpen(metric.id)}>
            <span className="metric-title">{metric.title}</span>
            <Newest metric={metric} times={times} />
            <Spark values={metric.whole} />
            <span className="metric-meaning">{metric.meaning}</span>
          </button>
        ))}
      </div>
    </Card>
  );
}

/** A ratio has no value while nothing happens; then the last one it had. */
function Newest({ metric, times }: { metric: Metric; times: number[] }) {
  const { value, ago: old } = latest(metric.whole, times) ?? { value: null, ago: 0 };
  return <b className={old ? "is-old" : ""}>{counted(value, metric.unit)}{old > 0 && <small>{span(old)}前</small>}</b>;
}

const known = (values: readonly Reading[]) => values.filter((value): value is number => value !== null);
const ROWS = 10;

function Detail({ metric, snapshot, theme, onClose }: {
  metric: Metric; snapshot: Snapshot; theme: Theme; onClose: () => void;
}) {
  const dialog = useRef<HTMLDialogElement>(null);
  const title = useId();
  const [table, setTable] = useState(false);
  useEffect(() => { dialog.current?.showModal(); }, []);
  const times = useMemo(() => ago(snapshot.times), [snapshot]);
  const series = useMemo((): Series[] =>
    metric.cpus.length ? metric.cpus : [{ name: metric.title, slot: 0, values: metric.whole }], [metric]);
  const values = known(metric.whole);
  const say = (value: Reading) => counted(value, metric.unit);
  const summary = metric.cpus.length ? metric.unit === "%" ? "全部 CPU 平均" : "全部 CPU 一起" : "整台机器";
  return (
    <dialog ref={dialog} className="detail" aria-labelledby={title} onClose={onClose}
      onClick={(event) => { if (event.target === dialog.current) dialog.current.close(); }}>
      <div className="detail-in">
        <header>
          <div>
            <h2 id={title}>{metric.title}</h2>
            <p>{metric.meaning}</p>
          </div>
          <button className="icon-button" onClick={() => dialog.current?.close()} aria-label="关上"><X size={20} /></button>
        </header>
        <dl className="numbers">
          <div><dt>现在（{summary}）</dt><dd>{say(last(metric.whole))}</dd></div>
          <div><dt>平均</dt><dd>{say(mean(values))}</dd></div>
          <div><dt>最高</dt><dd>{values.length ? say(Math.max(...values)) : NONE}</dd></div>
          <div><dt>最低</dt><dd>{values.length ? say(Math.min(...values)) : NONE}</dd></div>
        </dl>
        <Legend series={series} />
        <LineChart times={times} series={series} format={say} theme={theme} height={280}
          label={`${metric.title}，最近 ${span(snapshot.history * snapshot.interval)}${metric.cpus.length ? "，每个 CPU 一条线" : ""}`} />
        <footer>
          <code>{metric.derived ? metric.module : metric.id}</code>
          <button className="link" onClick={() => setTable(!table)}>{table ? "收起数字" : "看数字"}</button>
        </footer>
        {table && (
          <div className="table-box">
            <table>
              <thead><tr><th>时间</th>{series.map((one) => <th key={one.name}>{one.name}</th>)}</tr></thead>
              <tbody>
                {times.map((at, i) => ({ at, i })).slice(-ROWS).reverse().map(({ at, i }) => (
                  <tr key={i}><td>{at === 0 ? "现在" : `${Math.round(-at)} 秒前`}</td>
                    {series.map((one) => <td key={one.name}>{say(one.values[i] ?? null)}</td>)}</tr>
                ))}
              </tbody>
            </table>
          </div>
        )}
      </div>
    </dialog>
  );
}
