import { CircleCheck, CircleHelp, OctagonAlert, TriangleAlert } from "lucide-react";
import { type ReactNode, useId, useLayoutEffect, useRef, useState } from "react";
import type { State } from "../api.ts";

export function Card({ title, hint, aside, className = "", children }: {
  title?: ReactNode; hint?: ReactNode; aside?: ReactNode; className?: string; children: ReactNode;
}) {
  return (
    <section className={`card ${className}`}>
      {(title || aside) && (
        <header className="card-head">
          <div>
            {title && <h2>{title}</h2>}
            {hint && <p>{hint}</p>}
          </div>
          {aside}
        </header>
      )}
      {children}
    </section>
  );
}

const STATES = {
  ok: { icon: CircleCheck, word: "正常" },
  watch: { icon: TriangleAlert, word: "留意" },
  bad: { icon: OctagonAlert, word: "有问题" },
  unknown: { icon: CircleHelp, word: "未知" },
} as const;

export function StateIcon({ state, size = 20 }: { state: State; size?: number }) {
  const Icon = STATES[state].icon;
  return <Icon size={size} strokeWidth={2.2} aria-hidden />;
}

export function StateBadge({ state }: { state: State }) {
  return (
    <span className={`badge is-${state}`}>
      <StateIcon state={state} size={14} />
      {STATES[state].word}
    </span>
  );
}

/** One of a few choices, with a thumb that slides to the one picked. */
export function Segmented<T extends string | number>({ label, options, value, onPick, big = false }: {
  label: string; value: T; onPick: (value: T) => void; big?: boolean;
  options: readonly { value: T; label: ReactNode }[];
}) {
  const name = useId();
  const row = useRef<HTMLDivElement>(null);
  const [thumb, setThumb] = useState({ left: 0, width: 0 });
  useLayoutEffect(() => {
    const element = row.current;
    if (!element) return;
    const place = () => {
      const picked = element.querySelector<HTMLElement>("label:has(input:checked)");
      if (picked) setThumb({ left: picked.offsetLeft, width: picked.offsetWidth });
    };
    place();
    const watch = new ResizeObserver(place);
    watch.observe(element);
    return () => watch.disconnect();
  }, [value, options.length]);
  return (
    <div ref={row} className={`segmented ${big ? "is-big" : ""}`} role="radiogroup" aria-label={label}>
      <span className="thumb" style={{ width: thumb.width, transform: `translateX(${thumb.left}px)` }} />
      {options.map((option) => (
        <label key={option.value}>
          <input type="radio" name={name} checked={option.value === value}
            onChange={() => onPick(option.value)} />
          {option.label}
        </label>
      ))}
    </div>
  );
}

export function Empty({ icon, title, children }: {
  icon: ReactNode; title: string; children?: ReactNode;
}) {
  return (
    <div className="empty">
      <span className="empty-icon">{icon}</span>
      <strong>{title}</strong>
      {children && <p>{children}</p>}
    </div>
  );
}
