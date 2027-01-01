// Ten million direct calls, half of them nested: the cost of a frame.
function step(a: number, b: number): number { return a + b; }
function twice(a: number): number { return step(a, 1) + step(a, 2); }
let total = 0;
for (let i = 0; i < 3_000_000; i++)
  total = twice(total) % 1000003;
console.log(total);
