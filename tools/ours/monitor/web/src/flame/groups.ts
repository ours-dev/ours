/** What the server sorts functions into. The order is that of the palette, whose
 * neighbours are told apart by a colour-blind reader too; keep it in a bar. */
export const GROUPS: Record<string, { title: string; color: string }> = {
  user: { title: "用户程序", color: "var(--series-1)" },
  sched: { title: "调度", color: "var(--series-2)" },
  syscall: { title: "系统调用与对象", color: "var(--series-3)" },
  mm: { title: "内存", color: "var(--series-4)" },
  sync: { title: "锁与等待", color: "var(--series-5)" },
  irq: { title: "中断与时钟", color: "var(--series-6)" },
  kernel: { title: "内核其他部分", color: "var(--series-7)" },
  idle: { title: "空闲", color: "var(--ink-3)" },
  task: { title: "进程与线程", color: "var(--ink-3)" },
  root: { title: "全部", color: "var(--ink-3)" },
};

export const groupOf = (group: string) => GROUPS[group] ?? GROUPS.kernel!;
