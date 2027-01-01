interface Box<T> { readonly value: T; }
type Maybe = number | null;
const optional: Maybe = 3.5;
const box: Box<number> = { value: 7 };
const values: number[] = [0];
const apply = (value: number): number => value + box.value;

function read(): number[] { return values; }
function check(): void {
  if (values.length === 0) throw new Error("empty array");
  values[0] += 1;
  if (read() !== values || values.at(0) !== 1) throw new Error("array identity");
  if (optional !== 3.5 || apply(2) !== 9 || apply !== apply) throw new Error("constant identity");
}
check();
