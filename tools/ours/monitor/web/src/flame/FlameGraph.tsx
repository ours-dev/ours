import { type KeyboardEvent, type MouseEvent, useMemo, useRef, useState } from "react";
import type { Frame } from "../api.ts";
import { short } from "../lib/format.ts";
import { useWidth } from "../lib/hooks.ts";
import { groupOf } from "./groups.ts";
import { type Cell, hits, layout, ROOT } from "./layout.ts";

const ROW = 24;
const LEAST_PIXELS = 3;
/** Narrower than this and not even one letter of the name fits. */
const NAMED_PIXELS = 34;
const TIP_WIDTH = 340;

const up = (path: string) => path.includes(".") ? path.slice(0, path.lastIndexOf(".")) : ROOT;

/** Callers above, what they called below; width is time. A click looks into a
 * frame. Arrow keys walk the tree and Enter does what a click does. */
export function FlameGraph({ tree, focus, onFocus, search }: {
  tree: Frame; focus: string; onFocus: (path: string) => void; search: string;
}) {
  const [box, width] = useWidth<HTMLDivElement>();
  const graph = useRef<HTMLDivElement>(null);
  const cells = useMemo(() => layout(tree, focus, LEAST_PIXELS / Math.max(width, 1)), [tree, focus, width]);
  const [under, setUnder] = useState<{ cell: Cell; x: number; y: number } | null>(null);
  const [walked, setWalked] = useState(ROOT);
  const rows = Math.max(...cells.map((cell) => cell.depth)) + 1;

  const over = (event: MouseEvent) => {
    const path = (event.target as HTMLElement).closest<HTMLElement>("[data-path]")?.dataset.path;
    const cell = cells.find((one) => one.path === path);
    const edge = graph.current!.getBoundingClientRect();
    setUnder(cell ? { cell, x: event.clientX - edge.left, y: event.clientY - edge.top } : null);
  };
  const walk = (event: KeyboardEvent) => {
    const at = cells.find((cell) => cell.path === walked) ?? cells[0]!;
    const beside = cells.filter((cell) => cell.depth === at.depth).sort((a, b) => a.left - b.left);
    const here = beside.indexOf(at);
    const next = {
      ArrowUp: () => cells.find((cell) => cell.path === up(at.path)),
      ArrowDown: () => cells.find((cell) => cell.depth === at.depth + 1 && up(cell.path) === at.path),
      ArrowLeft: () => beside[here - 1],
      ArrowRight: () => beside[here + 1],
    }[event.key];
    if (next) {
      event.preventDefault();
      const cell = next();
      if (cell) {
        setWalked(cell.path);
        setUnder({ cell, x: cell.left * width, y: (cell.depth + 1) * ROW });
      }
    } else if (event.key === "Enter") onFocus(at.path);
    else if (event.key === "Escape") onFocus(ROOT);
  };

  return (
    <div ref={box} className="flame-box">
      <div ref={graph} className="flame" style={{ height: rows * ROW }} tabIndex={0} role="application"
        aria-label="火焰图。方向键在函数之间走，回车放大，Esc 回到全部。"
        onMouseMove={over} onMouseLeave={() => setUnder(null)} onKeyDown={walk} onBlur={() => setUnder(null)}
        onClick={(event) => {
          const path = (event.target as HTMLElement).closest<HTMLElement>("[data-path]")?.dataset.path;
          if (path !== undefined) onFocus(path === focus ? up(path) : path);
        }}>
        {cells.map((cell) => {
          const named = cell.width * width > NAMED_PIXELS;
          return <div key={cell.path} data-path={cell.path}
            className={`flame-cell ${named ? "is-named" : ""} ${cell.above ? "is-above" : ""} ${search ? hits(cell.frame, search) ? "is-hit" : "is-miss" : ""} ${under?.cell.path === cell.path ? "is-under" : ""}`}
            style={{
              left: `${cell.left * 100}%`, width: `calc(${cell.width * 100}% - 2px)`, top: cell.depth * ROW,
              ["--group" as string]: groupOf(cell.frame.group).color,
            }}>
            {named && (cell.path === ROOT ? "全部" : cell.frame.short)}
          </div>;
        })}
        {under && (
          <div className="tip flame-tip" role="status"
            style={{ left: Math.min(under.x + 14, Math.max(0, width - TIP_WIDTH)), top: under.y + 18, maxWidth: TIP_WIDTH }}>
            <strong>{under.cell.path === ROOT ? "全部" : under.cell.frame.name}</strong>
            <div><i style={{ background: groupOf(under.cell.frame.group).color }} />{groupOf(under.cell.frame.group).title}</div>
            <div>连同它调用的<b>{share(under.cell.frame.value, tree.value)}</b></div>
            <div>它自己<b>{share(under.cell.frame.self, tree.value)}</b></div>
          </div>
        )}
      </div>
    </div>
  );
}

const share = (samples: number, all: number) => `${short(100 * samples / all)}%（${samples} 次）`;
