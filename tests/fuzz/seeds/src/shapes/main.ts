// A loader fuzzer seed (engineering/vm-loader-hardening.html): the records phase 3
// added to a module. Object types (shape identities, with a recursive one),
// unions and string choices, tuples, generic classes and their dispatch,
// module state and its initializer, captured variables, thrown errors and
// register moves.

interface Named { readonly name: string; describe(): string; readonly nickname?: string }
interface Tree { value: number; children: Tree[] }
type Kind = "leaf" | "branch";
type Outcome = { ok: true; value: number } | { ok: false; reason: string };

abstract class Shape implements Named {
  constructor(readonly name: string) {}
  abstract area(): number;
  describe(): string { return `${this.name}:${this.area()}`; }
}

class Circle extends Shape {
  constructor(private readonly radius: number) { super("circle"); }
  area(): number { return 3 * this.radius * this.radius; }
}

class Rect extends Shape {
  constructor(private readonly width: number, private readonly height: number) { super("rect"); }
  area(): number { return this.width * this.height; }
  override describe(): string { return `[${super.describe()}]`; }
}

class Stack<T> {
  private readonly items: T[] = [];
  push(item: T): void { this.items.push(item); }
  pop(): T | undefined { return this.items.pop(); }
  map<U>(f: (item: T) => U): Stack<U> {
    const out = new Stack<U>();
    for (const item of this.items) out.push(f(item));
    return out;
  }
  get size(): number { return this.items.length; }
}

class Limit extends Error {
  constructor(readonly limit: number) { super(`over ${limit}`); }
}

let calls = 0;
const registry = new Map<string, number>();

function sumTree(tree: Tree): number {
  let total = tree.value;
  for (const child of tree.children) total += sumTree(child);
  return total;
}

function kindOf(tree: Tree): Kind { return tree.children.length === 0 ? "leaf" : "branch"; }

function divide(a: number, b: number): Outcome {
  calls += 1;
  return b === 0 ? { ok: false, reason: "zero" } : { ok: true, value: a / b };
}

function counter(start: number): () => number {
  let next = start;
  return () => { next += 1; return next; };
}

function bounded(value: number, limit: number): number {
  if (value > limit) throw new Limit(limit);
  return value;
}

function pair(left: number, right: string): [number, string] { return [left, right]; }

const shapes: Shape[] = [new Circle(2), new Rect(3, 4)];
const named: Named[] = [...shapes, { name: "literal", describe: () => "literal!", nickname: "lit" }];
let text = "";
for (const item of named) {
  text += item.describe() + (item.nickname ?? "");
  registry.set(item.name, text.length);
}

const tree: Tree = { value: 1, children: [{ value: 2, children: [] }, { value: 3, children: [{ value: 4, children: [] }] }] };
const stack = new Stack<number>();
stack.push(sumTree(tree));
stack.push(registry.get("rect") ?? 0);
const lengths = stack.map((item) => `${item}`).map((item) => item.length);

const next = counter(10);
next();
const outcome = divide(next(), 4);
const failed = divide(1, 0);
let caught = 0;
try {
  bounded(lengths.size + 5, 3);
} catch (error) {
  if (error instanceof Limit) caught = error.limit;
} finally {
  calls += 1;
}
const [first, second] = pair(caught, kindOf(tree));

const checks: boolean[] = [
  text === "circle:12[rect:12]literal!lit",
  sumTree(tree) === 10,
  lengths.size === 2,
  outcome.ok && outcome.value === 3,
  !failed.ok && failed.reason === "zero",
  first === 3 && second === "branch",
  calls === 3,
];
for (const check of checks) {
  if (!check) throw new Error("the shapes seed computed a wrong value");
}
console.log(text);
