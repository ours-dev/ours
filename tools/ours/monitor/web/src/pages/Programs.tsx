import { ArrowRight, ChevronDown, CircleCheck, CircleX, Flame as FlameIcon, Pause, Play, RotateCcw,
  Unplug } from "lucide-react";
import { type ReactNode, useCallback, useId, useState } from "react";
import { type CaptureSummary, post, type Profile, type Program, type Run, type Runs } from "../api.ts";
import { groupOf } from "../flame/groups.ts";
import { ago, short } from "../lib/format.ts";
import { usePolled } from "../lib/hooks.ts";
import { argumentsOf, caution, grouped, lasted, lineOf, printed } from "../lib/programs.ts";
import { Card, Empty, StateIcon } from "../ui/parts.tsx";

/** Longer than any default line takes. The sampling ends when the program does. */
const SAMPLED_FOR = 20;

export function ProgramsPage({ paused, onFlame }: { paused: boolean; onFlame: () => void }) {
  const [quick, setQuick] = useState(false);
  const every = quick ? 250 : 2000;
  const runs = usePolled<Runs>("/run", every, !paused || quick);
  const profile = usePolled<Profile>("/profile", every, !paused || quick);
  const [open, setOpen] = useState<string | null>(null);
  const [refused, setRefused] = useState<{ name: string; why: string } | null>(null);
  const sampling = profile.data?.state === "capturing" || profile.data?.state === "folding";
  const running = Object.values(runs.data?.runs ?? {}).some((run) => run.state === "running");
  const going = running || sampling;
  if (quick !== going) setQuick(going);

  const act = useCallback(async (name: string, path: string, body: unknown) => {
    setRefused(null);
    setOpen(name);
    try {
      await post(path, body);
    } catch (failure) {
      setRefused({ name, why: failure instanceof Error ? failure.message : String(failure) });
    }
    runs.refresh();
    profile.refresh();
  }, [runs.refresh, profile.refresh]);

  if (!runs.data || !profile.data) {
    return runs.error || profile.error ? (
      <div className="notice" role="alert">
        <Unplug size={18} aria-hidden />
        <span><strong>读不到程序</strong>。看看 `./ours monitor` 还在不在运行。</span>
      </div>
    ) : paused ? <Empty icon={<Pause />} title="画面停住了">点右上角的按钮继续更新。</Empty>
      : <Empty icon={<span className="spinner" />} title="正在读程序清单" />;
  }
  const { programs, can_run, now } = runs.data;
  const { history, can_capture, state, error, program: sampled } = profile.data;
  if (!programs.length) {
    return <Card><Empty icon={<Play />} title="这个镜像里没有能手动跑的程序">换一个镜像启动模拟器再看。</Empty></Card>;
  }
  return (
    <Card className="programs" title="程序"
      hint="在系统里跑一个程序，或者边跑边采样，看时间花在哪些函数里。一次跑一个，参数可以改。">
      {!can_run && <p className="refused">这个模拟器没有可以输入命令的串口，只能看，不能跑。</p>}
      {grouped(programs).map(([group, some]) => (
        <section key={group}>
          <h3>{group}</h3>
          <ul>
            {some.map((program) => (
              <Row key={program.name} program={program} now={now} run={runs.data!.runs[program.name]}
                capture={history.find((one) => one.program === program.name)}
                sampling={sampling && sampled === program.name}
                trouble={refused?.name === program.name ? refused.why
                  : state === "error" && sampled === program.name ? `没采成：${error}` : null}
                ready={!going && can_run} canSample={can_capture} open={open === program.name}
                onOpen={() => setOpen(open === program.name ? null : program.name)}
                onRun={(typed) => act(program.name, "/run", { program: program.name, arguments: typed })}
                onSample={(typed) => act(program.name, "/profile/capture", {
                  mode: "exec", targets: "both", seconds: SAMPLED_FOR, period_us: program.period_us,
                  command: lineOf(program, typed),
                })}
                onFlame={(id) => void post("/profile/select", { id }).then(onFlame, () => profile.refresh())} />
            ))}
          </ul>
        </section>
      ))}
    </Card>
  );
}

function Row({ program, run, capture, now, sampling, trouble, ready, canSample, open, onOpen, onRun, onSample,
  onFlame }: {
  program: Program; run: Run | undefined; capture: CaptureSummary | undefined; now: number;
  sampling: boolean; trouble: string | null; ready: boolean; canSample: boolean; open: boolean;
  onOpen: () => void; onRun: (typed: string) => void; onSample: (typed: string) => void;
  onFlame: (id: string) => void;
}) {
  const [typed, setTyped] = useState(() => argumentsOf(program, run, capture));
  const panel = useId();
  const running = run?.state === "running";
  const words = printed(run, capture);
  const told = Boolean(trouble || words);
  return (
    <li className={open && told ? "is-open" : ""}>
      <form className="program" onSubmit={(event) => { event.preventDefault(); if (ready) onRun(typed); }}>
        <div className="program-what">
          <strong>{program.name}</strong>
          <p>{program.about}</p>
        </div>
        <label className="program-line">
          <code>{program.name}</code>
          <input value={typed} onChange={(event) => setTyped(event.target.value)} spellCheck={false}
            autoCapitalize="off" autoComplete="off" placeholder="不用参数" aria-label={`${program.name} 的参数`} />
          {typed !== program.arguments && (
            <button type="button" className="icon-button" onClick={() => setTyped(program.arguments)}
              title="换回原来的参数" aria-label="换回原来的参数"><RotateCcw size={14} /></button>
          )}
        </label>
        <button type="button" className="program-how" onClick={onOpen} disabled={!told}
          aria-expanded={open && told} aria-controls={panel}>
          <How run={run} capture={capture} sampling={sampling} now={now} />
          {told && <ChevronDown className="chevron" size={16} aria-hidden />}
        </button>
        <div className="program-do">
          <button type="submit" className="quiet" disabled={!ready}><Play size={14} aria-hidden />运行</button>
          <button type="button" className="quiet" disabled={!ready || !canSample} onClick={() => onSample(typed)}
            title={canSample ? "边跑边采样" : "这个模拟器不能采样：缺少串口、日志，或者没有构建 prof-fold"}>
            <FlameIcon size={14} aria-hidden />采样</button>
        </div>
      </form>
      {open && told && (
        <div className={`program-more${running || sampling ? " is-old" : ""}`} id={panel}>
          {trouble && <p className="refused" role="alert">{trouble}</p>}
          {capture && <Hot capture={capture} other={capture.line !== lineOf(program, typed)} onFlame={() => onFlame(capture.id)} />}
          {words && <Printed {...words} />}
        </div>
      )}
    </li>
  );
}

function How({ run, capture, sampling, now }: {
  run: Run | undefined; capture: CaptureSummary | undefined; sampling: boolean; now: number;
}): ReactNode {
  if (sampling) return <span className="is-going"><span className="spinner" />正在采样</span>;
  if (run?.state === "running") {
    return <span className="is-going"><span className="spinner" />运行中 {lasted(Math.floor(now - run.began))}</span>;
  }
  if (!run) return <span className="muted">{capture ? `${ago(now - capture.ended)}采过样` : "还没跑过"}</span>;
  const passed = run.state === "passed";
  return (
    <span className={passed ? "is-passed" : "is-failed"}>
      {passed ? <CircleCheck size={16} aria-hidden /> : <CircleX size={16} aria-hidden />}
      <span>{passed ? lasted(run.ended! - run.began) : "没成功"}<small>{ago(now - run.ended!)}</small></span>
    </span>
  );
}

/** |other|: it is of another line than the one in the row, so it says which. */
function Hot({ capture, other, onFlame }: { capture: CaptureSummary; other: boolean; onFlame: () => void }) {
  const warned = caution(capture);
  const most = Math.max(...capture.hot.map((one) => one.pct), 0.01);
  return (
    <section>
      <header>
        <h4>时间花在哪</h4>
        <button type="button" className="link" onClick={onFlame}>看完整火焰图<ArrowRight size={14} aria-hidden /></button>
      </header>
      {other && <p className="hot-of muted">采样的是 <code>{capture.line}</code></p>}
      <ol className="hot-few">
        {capture.hot.map((one) => (
          <li key={one.name} title={`${one.name}\n${groupOf(one.group).title}`}>
            <span className="hot-name"><i style={{ background: groupOf(one.group).color }} /><span>{one.short}</span></span>
            <span className="hot-bar"><i style={{ width: `${100 * one.pct / most}%` }} /></span>
            <b>{short(one.pct)}%</b>
          </li>
        ))}
      </ol>
      {warned && <p className="few"><StateIcon state="watch" size={16} />{warned}</p>}
    </section>
  );
}

function Printed({ output, error, clean }: { output: string[]; error: string | null; clean: boolean }) {
  return (
    <section>
      <header><h4>打印了什么</h4></header>
      {error && <p className="refused">{error}</p>}
      {output.length > 0 ? <pre tabIndex={0} aria-label="程序打印的最后几行">{output.join("\n")}</pre>
        : !error && <p className="muted">{clean ? "什么都没打印，正常结束。" : "什么都没打印。"}</p>}
    </section>
  );
}
