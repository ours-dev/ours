import { LineChart as Lines } from "echarts/charts";
import { GridComponent, TooltipComponent } from "echarts/components";
import { init, type EChartsType, use } from "echarts/core";
import { CanvasRenderer } from "echarts/renderers";
import { useEffect, useRef } from "react";
import { NONE } from "../lib/format.ts";
import type { Theme } from "../lib/hooks.ts";
import type { Series } from "../lib/series.ts";

use([Lines, GridComponent, TooltipComponent, CanvasRenderer]);

interface Props {
  /** Seconds back from now: -119 … 0. */
  times: readonly number[];
  series: readonly Series[];
  format: (value: number) => string;
  theme: Theme;
  /** The top of the scale, when the unit has one. */
  top?: number;
  height?: number;
  label: string;
}

const when = (seconds: number): string => seconds > -0.5 ? "现在"
  : seconds <= -60 && Math.round(seconds) % 60 === 0 ? `${Math.round(-seconds / 60)} 分钟前`
    : `${Math.round(-seconds)} 秒前`;

function tooltip(at: number, rows: readonly { series: Series; value: number | null }[],
  format: (value: number) => string): HTMLElement {
  const box = document.createElement("div");
  box.className = "tip";
  box.append(Object.assign(document.createElement("time"), { textContent: when(at) }));
  for (const { series, value } of rows) {
    const row = document.createElement("div");
    const key = document.createElement("i");
    key.style.background = `var(--series-${series.slot + 1})`;
    row.append(key, Object.assign(document.createElement("span"), { textContent: series.name }),
      Object.assign(document.createElement("b"), { textContent: value === null ? NONE : format(value) }));
    box.append(row);
  }
  return box;
}

export function LineChart({ times, series, format, theme, top, height = 220, label }: Props) {
  const box = useRef<HTMLDivElement>(null);
  const chart = useRef<EChartsType>(null);

  useEffect(() => {
    const element = box.current!;
    const made = init(element, null, { renderer: "canvas" });
    chart.current = made;
    const watch = new ResizeObserver(() => made.resize());
    watch.observe(element);
    return () => {
      watch.disconnect();
      made.dispose();
    };
  }, []);

  useEffect(() => {
    const css = getComputedStyle(document.documentElement);
    const token = (name: string) => css.getPropertyValue(name).trim();
    const text = { color: token("--ink-2"), fontSize: 11, fontFamily: token("--font") };
    chart.current?.setOption({
      animation: false,
      grid: { left: 2, right: 14, top: 12, bottom: 2, outerBoundsMode: "same", outerBoundsContain: "axisLabel" },
      xAxis: {
        type: "value", min: times[0] ?? -1, max: 0, splitNumber: 6,
        axisLine: { lineStyle: { color: token("--line") } }, axisTick: { show: false },
        splitLine: { show: false },
        axisLabel: { ...text, formatter: when, hideOverlap: true, showMinLabel: false, alignMaxLabel: "right" },
      },
      yAxis: {
        type: "value", min: 0, max: top, splitNumber: 3, interval: top === undefined ? undefined : top / 4,
        // Zero, where the line would stand, is now: the right edge.
        axisLine: { show: false }, axisTick: { show: false },
        axisLabel: { ...text, formatter: (value: number) => value === 0 ? "0" : format(value) },
        splitLine: { lineStyle: { color: token("--line") } },
      },
      tooltip: {
        trigger: "axis", confine: true, transitionDuration: 0.1, padding: 0,
        backgroundColor: "transparent", borderWidth: 0, extraCssText: "box-shadow:none",
        axisPointer: { type: "line", lineStyle: { color: token("--ink-3"), type: "solid", width: 1 } },
        formatter: (points: unknown) => {
          const at = (points as { dataIndex: number }[])[0]?.dataIndex ?? 0;
          return tooltip(times[at] ?? 0,
            series.map((one) => ({ series: one, value: one.values[at] ?? null })), format);
        },
      },
      series: series.map((one) => ({
        type: "line", name: one.name, showSymbol: false, symbolSize: 8, connectNulls: false,
        color: token(`--series-${one.slot + 1}`),
        lineStyle: { width: 2, join: "round", cap: "round" },
        areaStyle: series.length === 1 ? { opacity: 0.1 } : undefined,
        data: times.map((at, i) => [at, one.values[i] ?? null]),
      })),
    }, { replaceMerge: ["series"] });
  }, [times, series, format, theme, top]);

  return <div ref={box} className="chart" style={{ height }} role="img" aria-label={label} />;
}

export function Legend({ series }: { series: readonly Series[] }) {
  if (series.length < 2) return null;
  return (
    <ul className="legend">
      {series.map((one) => (
        <li key={one.name}><i style={{ background: `var(--series-${one.slot + 1})` }} />{one.name}</li>
      ))}
    </ul>
  );
}
