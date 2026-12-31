import { Camera, FileUp, Flame as FlameIcon, RotateCcw, ScrollText, Search } from "lucide-react";
import { useCallback, useId, useMemo, useState } from "react";
import { type Capture, get, type HotFunction, post, type Profile, type Runs } from "../api.ts";
import { FlameGraph } from "../flame/FlameGraph.tsx";
import { GROUPS, groupOf } from "../flame/groups.ts";
import { matched, ROOT, withoutIdle } from "../flame/layout.ts";
import { short } from "../lib/format.ts";
import { usePolled } from "../lib/hooks.ts";
import { Card, Empty, Segmented, StateIcon } from "../ui/parts.tsx";

type Mode = "watch" | "exec" | "demo";

const MODES: { value: Mode; label: string; about: string }[] = [
  { value: "watch", label: "看现在", about: "不另外做什么，只看系统此刻在忙的事。" },
  { value: "exec", label: "看一个程序", about: "启动这个程序，边跑边采，它结束就停。" },
  { value: "demo", label: "演示", about: "采样程序自己造一点活，不到一秒，用来认识火焰图。" },
];
const TARGETS = [{ value: "both", label: "都要" }, { value: "kernel", label: "只看内核" }, { value: "user", label: "只看用户程序" }] as const;
const SECONDS = [3, 5, 10, 20];
/** A program that lasts 30 ms needs looks closer together to be seen at all. */
const PERIOD_US: Record<Mode, number> = { watch: 1000, exec: 200, demo: 1000 };

/** The same capture is the same object, so that a poll does not draw it anew. */
const kept = (before: Profile | null, now: Profile): Profile =>
  before?.active && before.active.id === now.active?.id ? { ...now, active: before.active } : now;

export function FlamePage({ paused }: { paused: boolean }) {
  const [quick, setQuick] = useState(false);
  const { data, refresh } = usePolled<Profile>("/profile", quick ? 500 : 4000, !paused || quick, kept);
  const going = data?.state === "capturing" || data?.state === "folding";
  if (quick !== going && data) setQuick(going);
  const [refused, setRefused] = useState<string | null>(null);

  const act = useCallback(async (path: string, body: unknown) => {
    setRefused(null);
    try {
      await post<Profile>(path, body);
    } catch (failure) {
      setRefused(failure instanceof Error ? failure.message : String(failure));
    }
    refresh();
  }, [refresh]);

  if (!data) return <Empty icon={<span className="spinner" />} title="正在读取采样记录" />;
  return (
    <>
      <CaptureBar profile={data} going={going} act={act} refused={refused ?? (data.state === "error" ? data.error : null)} />
      {data.active ? <Shown key={data.active.id} capture={data.active} /> : (
        <Card>
          <Empty icon={<FlameIcon />} title="还没有采样">
            火焰图告诉你时间花在哪些函数里：每隔一小会儿记下 CPU 正在跑哪个函数、是谁调用的，次数越多就画得越宽。点上面的“开始采样”试试。
          </Empty>
        </Card>
      )}
    </>
  );
}

function CaptureBar({ profile, going, act, refused }: {
  profile: Profile; going: boolean; act: (path: string, body: unknown) => Promise<void>; refused: string | null;
}) {
  const [mode, setMode] = useState<Mode>("watch");
  const [targets, setTargets] = useState<(typeof TARGETS)[number]["value"]>("both");
  const [seconds, setSeconds] = useState(5);
  const [command, setCommand] = useState("syscall_contract");
  const [known, setKnown] = useState<Runs["programs"]>([]);
  const list = useId();
  const pick = (next: Mode) => {
    setMode(next);
    if (next === "exec" && !known.length) void get<Runs>("/run").then((runs) => setKnown(runs.programs), () => {});
  };
  const length = mode === "demo" ? 1 : seconds;
  const done = profile.state === "folding" ? 1 : Math.min(1, (profile.elapsed ?? 0) / length);

  return (
    <Card title="采一次样" hint={MODES.find((one) => one.value === mode)!.about}
      aside={(
        <div className="more">
          <button className="link" disabled={going || !profile.has_log} onClick={() => act("/profile/from-log", {})}>
            <ScrollText size={15} aria-hidden />从串口日志里找</button>
          <label className="link">
            <FileUp size={15} aria-hidden />打开文件
            <input type="file" accept=".txt,.folded,.log" onChange={async (event) => {
              const file = event.target.files?.[0];
              event.target.value = "";
              if (file) await act("/profile/import", { text: await file.text(), label: file.name });
            }} />
          </label>
        </div>
      )}>
      <div className="capture">
        <Field title="采什么"><Segmented label="采什么" value={mode} onPick={pick} options={MODES} /></Field>
        {mode === "exec" && (
          <Field title="程序">
            <input className="text" list={list} value={command} onChange={(event) => setCommand(event.target.value)}
              aria-label="要运行的程序" spellCheck={false} />
            <datalist id={list}>{known.map((one) => <option key={one.name} value={one.line}>{one.title}</option>)}</datalist>
          </Field>
        )}
        {mode === "watch" && (
          <Field title="多久"><Segmented label="多久" value={seconds} onPick={setSeconds}
            options={SECONDS.map((value) => ({ value, label: `${value} 秒` }))} /></Field>
        )}
        {mode !== "demo" && (
          <Field title="范围"><Segmented label="范围" value={targets} onPick={setTargets} options={TARGETS} /></Field>
        )}
        <button className="primary" disabled={going || !profile.can_capture || (mode === "exec" && !command.trim())}
          onClick={() => act("/profile/capture",
            { mode, targets, seconds, period_us: PERIOD_US[mode], command: command.trim() })}>
          {going ? <span className="spinner" /> : <Camera size={17} />}
          {profile.state === "folding" ? "正在整理" : going ? "正在采样" : "开始采样"}
        </button>
      </div>
      {going && <div className="progress" role="progressbar" aria-valuenow={Math.round(done * 100)}><i style={{ width: `${done * 100}%` }} /></div>}
      {refused && !going && <p className="refused" role="alert">{refused}</p>}
      {!profile.can_capture && <p className="muted">这个模拟器不能现场采样：缺少串口、日志，或者没有构建 prof-fold。仍然可以打开文件。</p>}
      {profile.history.length > 0 && (
        <div className="history" role="group" aria-label="采过的样">
          {profile.history.map((one) => (
            <button key={one.id} aria-pressed={one.id === profile.active_id} onClick={() => act("/profile/select", { id: one.id })}>
              <strong>{one.label}</strong><span>{one.created_at} · {short(one.total_samples)} 次</span>
            </button>
          ))}
        </div>
      )}
    </Card>
  );
}

function Field({ title, children }: { title: string; children: React.ReactNode }) {
  return <div className="field"><span>{title}</span>{children}</div>;
}

const ORDER = Object.keys(GROUPS);
/** Fewer than this and a share is off by a tenth or more by chance alone. */
const ENOUGH_SAMPLES = 100;

function Shown({ capture }: { capture: Capture }) {
  const busyTree = useMemo(() => withoutIdle(capture.tree), [capture]);
  const [idle, setIdle] = useState(busyTree === null);
  const [focus, setFocus] = useState(ROOT);
  const [search, setSearch] = useState("");
  const tree = idle || !busyTree ? capture.tree : busyTree;
  const parts = capture.subsystem_breakdown.toSorted((a, b) => ORDER.indexOf(a.group) - ORDER.indexOf(b.group));
  const hot = capture.top_self.find((one) => one.group !== "idle");
  const wanted = search.trim();
  const busy = busyTree?.value ?? 0;

  return (
    <>
      <Card title={busyTree === null ? "这段时间 CPU 都闲着"
        : <>CPU 有 {short(capture.active_compute_pct)}% 的时间在干活{hot && busy >= ENOUGH_SAMPLES && <>，最花时间的是 <code title={hot.name}>{hot.short}</code></>}</>}
        hint={`${short(capture.total_samples)} 次采样，内核 ${short(capture.kernel_samples)} 次，用户程序 ${short(capture.user_samples)} 次。${capture.meta.dropped ? `丢了 ${short(capture.meta.drop_rate_pct)}%，比例仍可参考。` : ""}`}>
        <div className="parts" role="img" aria-label={parts.map((part) => `${groupOf(part.group).title} ${part.pct}%`).join("，")}>
          {parts.map((part) => (
            <i key={part.group} title={`${groupOf(part.group).title}：${short(part.pct)}%（${part.samples} 次）`}
              style={{ flexGrow: part.samples, background: groupOf(part.group).color }} />
          ))}
        </div>
        {busy > 0 && busy < ENOUGH_SAMPLES && (
          <p className="few"><StateIcon state="watch" size={16} />
            干活的样本只有 {busy} 次，太少了，比例只能当参考。让程序多跑一会儿，或者采久一点。</p>
        )}
        <ul className="legend is-dots">
          {parts.map((part) => (
            <li key={part.group}><i style={{ background: groupOf(part.group).color }} />{groupOf(part.group).title} <b>{short(part.pct)}%</b></li>
          ))}
        </ul>
      </Card>
      <Card title="火焰图" hint="从上往下是一层层调用，越宽越花时间。点一格放大，再点一次退回上一层。"
        aside={(
          <div className="flame-tools">
            <label className="search">
              <Search size={16} aria-hidden />
              <input type="search" placeholder="找函数" value={search} onChange={(event) => setSearch(event.target.value)} aria-label="在火焰图里找函数" />
            </label>
            {busyTree && (
              <label className="switch">
                <input type="checkbox" role="switch" checked={idle} onChange={() => { setIdle(!idle); setFocus(ROOT); }} />
                <i />算上空闲
              </label>
            )}
            <button className="link" disabled={focus === ROOT} onClick={() => setFocus(ROOT)}><RotateCcw size={15} aria-hidden />看全部</button>
          </div>
        )}>
        {wanted && <p className="muted">名字里有“{wanted}”的占 {short(100 * matched(tree, wanted) / tree.value)}%</p>}
        <FlameGraph tree={tree} focus={focus} onFocus={setFocus} search={wanted} />
      </Card>
      <Hot capture={capture} onPick={setSearch} />
    </>
  );
}

function Hot({ capture, onPick }: { capture: Capture; onPick: (name: string) => void }) {
  const [by, setBy] = useState<"self" | "total">("self");
  const rows = (by === "self" ? capture.top_self : capture.top_total)
    .filter((one) => one.group !== "idle").slice(0, 15);
  const share = (one: HotFunction) => by === "self" ? one.self_pct : one.total_pct;
  const most = Math.max(...rows.map(share), 0.01);
  if (!rows.length) return null;
  return (
    <Card title="最花时间的函数" hint={by === "self" ? "只算函数自己的代码。要优化，先看这里。" : "连它调用的函数一起算。用来找是谁带来的。"}
      aside={<Segmented label="怎么算" value={by} onPick={setBy}
        options={[{ value: "self", label: "它自己" }, { value: "total", label: "连同它调用的" }]} />}>
      <ol className="hot">
        {rows.map((one) => (
          <li key={one.name}>
            <button title={`${one.name}\n点一下，在火焰图里标出来`} onClick={() => onPick(one.name)}>
              <span className="hot-name"><i style={{ background: groupOf(one.group).color }} />{one.short}</span>
              <span className="hot-bar"><i style={{ width: `${100 * share(one) / most}%` }} /></span>
              <b>{short(share(one))}%</b>
            </button>
          </li>
        ))}
      </ol>
    </Card>
  );
}
