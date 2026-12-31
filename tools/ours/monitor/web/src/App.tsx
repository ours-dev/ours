import { Moon, Pause, Play, Sun, Unplug } from "lucide-react";
import { useEffect, useState } from "react";
import type { Snapshot, Tasks } from "./api.ts";
import { usePolled, useTheme } from "./lib/hooks.ts";
import { type Held, steady } from "./lib/steady.ts";
import { tabOf, TABS, type TabId } from "./lib/tabs.ts";
import { FlamePage } from "./pages/Flame.tsx";
import { Machine } from "./pages/Machine.tsx";
import { Metrics } from "./pages/Metrics.tsx";
import { Overview } from "./pages/Overview.tsx";
import { ProgramsPage } from "./pages/Programs.tsx";
import { TasksPage } from "./pages/Tasks.tsx";
import { Empty, Segmented } from "./ui/parts.tsx";

function useTab(): [TabId, (tab: TabId) => void] {
  const [tab, setTab] = useState(() => tabOf(location.hash));
  useEffect(() => {
    const moved = () => setTab(tabOf(location.hash));
    addEventListener("hashchange", moved);
    return () => removeEventListener("hashchange", moved);
  }, []);
  return [tab, (next) => { location.hash = next; }];
}

/** The snapshot's areas without the flicker of a single look. */
function useAreas(snapshot: Snapshot | null) {
  const [seen, setSeen] = useState<Snapshot | null>(null);
  const [held, setHeld] = useState<Map<string, Held>>(new Map());
  if (snapshot && snapshot !== seen) {
    setSeen(snapshot);
    setHeld(steady(held, snapshot.health.areas));
  }
  return [...held.values()].map((area) => area.shown);
}

export function App() {
  const [tab, setTab] = useTab();
  const [theme, toggleTheme] = useTheme();
  const [paused, setPaused] = useState(false);
  const { data, error } = usePolled<Snapshot>("/data", 1000, !paused);
  const tasks = usePolled<Tasks>("/tasks", 1000, !paused && tab === "tasks");
  const areas = useAreas(data);
  const trouble = error ? "连不上监视器" : data?.error ? "读不到模拟器" : null;

  return (
    <>
      <header className="bar">
        <div className="bar-in">
          <div className="brand">
            <svg viewBox="0 0 32 32" width="28" height="28" aria-hidden>
              <rect width="32" height="32" rx="9" fill="var(--accent)" />
              <path d="M6 17h5l3-8 5 14 3-6h4" fill="none" stroke="#fff" strokeWidth="2.6"
                strokeLinecap="round" strokeLinejoin="round" />
            </svg>
            <strong>ours 监视器</strong>
            {data?.name && <span className="machine">{data.name} · {data.cpus} 个 CPU</span>}
          </div>
          <Segmented label="页面" value={tab} onPick={setTab}
            options={TABS.map((one) => ({ value: one.id, label: one.title }))} big />
          <div className="bar-tools">
            <span className={`live ${trouble ? "is-bad" : paused ? "is-paused" : ""}`} role="status">
              <i />{trouble ?? (paused ? "已暂停" : "实时")}
            </span>
            <button className="icon-button" onClick={() => setPaused(!paused)}
              title={paused ? "继续更新" : "停住画面"} aria-label={paused ? "继续更新" : "停住画面"}>
              {paused ? <Play size={18} /> : <Pause size={18} />}
            </button>
            <button className="icon-button" onClick={toggleTheme}
              title={theme === "dark" ? "换成浅色" : "换成深色"} aria-label="切换深浅色">
              {theme === "dark" ? <Sun size={18} /> : <Moon size={18} />}
            </button>
          </div>
        </div>
      </header>
      <main key={tab} className="page">
        {tab === "tasks" ? <TasksPage tasks={tasks.data} error={tasks.error} paused={paused} /> : <>
        {trouble && (
          <div className="notice" role="alert">
            <Unplug size={18} aria-hidden />
            <span><strong>{trouble}</strong>。{error
              ? "看看 `./ours monitor` 还在不在运行。" : `下面是断开之前的数据。原因：${data?.error}`}</span>
          </div>
        )}
        {!data ? !trouble && (
          <Empty icon={<span className="spinner" />} title="正在等第一组数据" />
        ) : tab === "overview" ? (
          <Overview snapshot={data} areas={areas} />
        ) : tab === "machine" ? <Machine snapshot={data} />
          : tab === "programs" ? <ProgramsPage paused={paused} onFlame={() => setTab("flame")} />
          : tab === "flame" ? <FlamePage paused={paused} />
            : <Metrics snapshot={data} theme={theme} />}
        </>}
      </main>
    </>
  );
}
