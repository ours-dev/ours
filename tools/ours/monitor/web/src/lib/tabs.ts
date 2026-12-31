export const TABS = [
  { id: "overview", title: "总览" },
  { id: "machine", title: "CPU 与内存" },
  { id: "programs", title: "程序" },
  { id: "flame", title: "火焰图" },
  { id: "metrics", title: "全部指标" },
  { id: "tasks", title: "任务" },
] as const;

export type TabId = (typeof TABS)[number]["id"];

export const tabOf = (hash: string): TabId =>
  TABS.find((tab) => `#${tab.id}` === hash)?.id ?? "overview";
