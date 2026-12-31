import { useId } from "react";
import type { Reading } from "../api.ts";

const WIDTH = 200;
const HEIGHT = 48;

/** The runs of known values as lines, and the areas under them. */
function shapes(values: readonly Reading[], top: number): { line: string; area: string } {
  const step = WIDTH / Math.max(1, values.length - 1);
  const y = (value: number) => HEIGHT - 3 - (HEIGHT - 8) * value / top;
  let line = "";
  let area = "";
  let from = -1;
  values.forEach((value, i) => {
    if (value === null) return;
    const x = i * step;
    if (from < 0 || values[i - 1] === null) {
      from = x;
      line += `M${x.toFixed(1)} ${y(value).toFixed(1)}`;
      area += `M${x.toFixed(1)} ${HEIGHT}L${x.toFixed(1)} ${y(value).toFixed(1)}`;
    } else {
      line += `L${x.toFixed(1)} ${y(value).toFixed(1)}`;
      area += `L${x.toFixed(1)} ${y(value).toFixed(1)}`;
    }
    if (i === values.length - 1 || values[i + 1] === null) area += `L${x.toFixed(1)} ${HEIGHT}Z`;
  });
  return { line, area };
}

/** The shape of a series, without axes. |top| makes several comparable. */
export function Spark({ values, top, className = "" }: {
  values: readonly Reading[]; top?: number; className?: string;
}) {
  const id = useId();
  // One value has no shape.
  if (values.filter((value) => value !== null).length < 2) return <svg className={`spark ${className}`} aria-hidden />;
  const highest = top ?? Math.max(...values.map((value) => value ?? 0), 1e-9) * 1.1;
  const { line, area } = shapes(values, highest);
  return (
    <svg className={`spark ${className}`} viewBox={`0 0 ${WIDTH} ${HEIGHT}`} preserveAspectRatio="none" aria-hidden>
      <defs>
        <linearGradient id={id} x1="0" y1="0" x2="0" y2="1">
          <stop offset="0" stopColor="currentColor" stopOpacity="0.22" />
          <stop offset="1" stopColor="currentColor" stopOpacity="0" />
        </linearGradient>
      </defs>
      <path d={area} fill={`url(#${id})`} />
      <path d={line} fill="none" stroke="currentColor" strokeWidth="2" strokeLinejoin="round"
        strokeLinecap="round" vectorEffect="non-scaling-stroke" />
    </svg>
  );
}
