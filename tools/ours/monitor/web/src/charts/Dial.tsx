import { useTween } from "../lib/hooks.ts";

const RADIUS = 52;
const TURN = 0.75;
const ROUND = 2 * Math.PI * RADIUS;

/** A share of 100, as an arc open at the bottom. */
export function Dial({ share, label, note, active }: {
  share: number | null; label: string; note: string; active: boolean;
}) {
  const shown = useTween(share ?? 0);
  const arc = ROUND * TURN;
  return (
    <figure className="dial" aria-label={`${label}：${share === null ? "未知" : `${Math.round(share)}%`}，${note}`}>
      <svg viewBox="0 0 128 116" aria-hidden>
        <g fill="none" strokeWidth="10" strokeLinecap="round" transform="rotate(135 64 64)">
          <circle className="dial-track" cx="64" cy="64" r={RADIUS} strokeDasharray={`${arc} ${ROUND}`} />
          {shown > 0.4 && (
            <circle className="dial-value" cx="64" cy="64" r={RADIUS}
              strokeDasharray={`${arc * Math.min(100, shown) / 100} ${ROUND}`} />
          )}
        </g>
        <text className="dial-number" x="64" y="74" textAnchor="middle">
          {share === null ? "—" : Math.round(shown)}
          {share !== null && <tspan className="dial-unit" dx="2">%</tspan>}
        </text>
      </svg>
      <figcaption>
        <strong>{label}</strong>
        <span className={active ? "dial-note is-active" : "dial-note"} title={note}>{note}</span>
      </figcaption>
    </figure>
  );
}
