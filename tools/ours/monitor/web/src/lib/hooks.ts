import { useCallback, useEffect, useEffectEvent, useLayoutEffect, useRef, useState } from "react";
import { get } from "../api.ts";

export interface Polled<T> {
  data: T | null;
  /** Why the last try failed. |data| is then that of the last one that did not. */
  error: string | null;
  refresh: () => void;
}

/** Asks for |path| again |every| ms after each answer, while the page is seen. */
export function usePolled<T>(path: string, every: number, on = true,
  merge: (before: T | null, now: T) => T = (_, now) => now): Polled<T> {
  const [data, setData] = useState<T | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [turn, setTurn] = useState(0);
  const refresh = useCallback(() => setTurn((count) => count + 1), []);
  const take = useEffectEvent((now: T) => {
    setData((before) => merge(before, now));
    setError(null);
  });

  useEffect(() => {
    if (!on) return;
    const stop = new AbortController();
    let timer = 0;
    const ask = async () => {
      if (!document.hidden) {
        try {
          take(await get<T>(path, stop.signal));
        } catch (failure) {
          if (stop.signal.aborted) return;
          setError(failure instanceof Error ? failure.message : String(failure));
        }
      }
      if (!stop.signal.aborted) timer = window.setTimeout(ask, every);
    };
    void ask();
    return () => {
      stop.abort();
      clearTimeout(timer);
    };
  }, [path, every, on, turn]);

  return { data, error, refresh };
}

const still = () => matchMedia("(prefers-reduced-motion: reduce)").matches;

/** Follows |target| smoothly, for a number that would otherwise jump each second. */
export function useTween(target: number, ms = 600): number {
  const [value, setValue] = useState(target);
  const from = useRef(target);
  useEffect(() => {
    if (still() || document.hidden) {
      from.current = target;
      setValue(target);
      return;
    }
    const start = from.current;
    const began = performance.now();
    let frame = requestAnimationFrame(function step(now) {
      const done = Math.min(1, (now - began) / ms);
      from.current = start + (target - start) * (1 - (1 - done) ** 3);
      setValue(from.current);
      if (done < 1) frame = requestAnimationFrame(step);
    });
    return () => cancelAnimationFrame(frame);
  }, [target, ms]);
  return value;
}

export type Theme = "light" | "dark";

/** The system's theme until the reader picks one. */
export function useTheme(): [Theme, () => void] {
  const [picked, setPicked] = useState(() => localStorage.getItem("ours-monitor-theme") as Theme | null);
  const [system, setSystem] = useState<Theme>(() =>
    matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light");
  useEffect(() => {
    const query = matchMedia("(prefers-color-scheme: dark)");
    const changed = () => setSystem(query.matches ? "dark" : "light");
    query.addEventListener("change", changed);
    return () => query.removeEventListener("change", changed);
  }, []);
  const theme = picked ?? system;
  useLayoutEffect(() => { document.documentElement.dataset.theme = theme; }, [theme]);
  const toggle = useCallback(() => {
    const next = theme === "dark" ? "light" : "dark";
    localStorage.setItem("ours-monitor-theme", next);
    setPicked(next);
  }, [theme]);
  return [theme, toggle];
}

/** The width of an element as it is laid out. */
export function useWidth<E extends HTMLElement>(): [React.RefObject<E | null>, number] {
  const ref = useRef<E>(null);
  const [width, setWidth] = useState(0);
  useLayoutEffect(() => {
    const element = ref.current;
    if (!element) return;
    const watch = new ResizeObserver(() => setWidth(element.clientWidth));
    watch.observe(element);
    setWidth(element.clientWidth);
    return () => watch.disconnect();
  }, []);
  return [ref, width];
}
