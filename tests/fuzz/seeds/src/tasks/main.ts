// A loader fuzzer seed (engineering/vm-loader-hardening.html): async functions and
// captured mutable variables, so the module requires relocating stores and
// carries capture cells, and its run goes through fibers.

interface Job { id: number; cost: number }

async function work(job: Job): Promise<number> {
  await Promise.resolve();
  if (job.cost < 0) throw new Error(`job ${job.id} has a negative cost`);
  return job.cost * 2;
}

async function runAll(jobs: Job[]): Promise<number> {
  let total = 0;
  const done: number[] = [];
  const record = (id: number, value: number): void => { total += value; done.push(id); };
  for (const job of jobs) {
    try {
      record(job.id, await work(job));
    } catch (error) {
      record(job.id, -1);
    }
  }
  const all = await Promise.all(jobs.filter((job) => job.cost >= 0).map((job) => work(job)));
  return total + all.length + done.length;
}

async function main(): Promise<void> {
  const total = await runAll([{ id: 1, cost: 3 }, { id: 2, cost: -1 }, { id: 3, cost: 5 }]);
  if (total !== 20) throw new Error(`the tasks seed computed ${total}`);
  console.log(`tasks ${total}`);
}

await main();
