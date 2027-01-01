// spec: INTRINSIC-004(5), OPCODE-006(1)
// One program that uses every shape of charge, so that a native and a WebAssembly run can be held
// to the same units and the same step at which a budget ends:
// - an instruction charged from its operand: a constant's text, an object's slots;
// - an intrinsic charged from its operands' sizes before it runs: joining and searching text,
//   copying an array, parsing a number;
// - a walk charged for what it visited: the code points of text that is not ASCII;
// - the frames of async calls, and their settlement.
interface Link { value: number; next: Link | undefined; }

function chain(length: number): Link | undefined {
  let head: Link | undefined;
  for (let i = 0; i < length; i++) head = { value: i, next: head };
  return head;
}

function total(link: Link | undefined): number {
  let sum = 0;
  for (; link; link = link.next) sum += link.value;
  return sum;
}

async function later(a: number, b: number): Promise<number> {
  await Promise.resolve();
  return a + b;
}

let text = "0123456789abcdef";
for (let i = 0; i < 12; i++) text += text;
const wide = "héllo wörld €uro 😀 ".repeat(20);
const numbers = Array.from({ length: 300 }, (_, i) => 299 - i);
const sorted = numbers.slice().sort((a, b) => a - b);
const sums = await Promise.all([later(40, 2), later(1, 2)]);
if (sorted.length <= 7 || numbers.length <= 7) throw new Error("short array");
console.log(text.length, text.indexOf("ef0"), total(chain(2000)), [...wide].length, wide.toUpperCase().length,
  Number("1".repeat(300)), sorted[7], numbers[7], sums.join(" "));
