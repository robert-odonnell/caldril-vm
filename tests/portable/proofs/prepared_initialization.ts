// spec: CONTRACT-HOST-012(3), VM-ISO-011(1)
class Cell {
  value: number;
  constructor(value: number) { this.value = value; }
}

const cells: [Cell, Cell] = [new Cell(40), new Cell(2)];
const lookup = new Map<Cell, string>();
function initializeLookup(): number {
  lookup.set(cells[0], "first");
  lookup.set(cells[1], "second");
  return lookup.size;
}
const initialized = initializeLookup();

export function verify(): void {
  const first = cells[0];
  first.value += cells[1].value;
  console.log(lookup.get(first) + ":" + first.value + ":" + initialized);
}

export function verifyConcurrent(): void {
  const first = cells[0];
  first.value += cells[1].value;
  console.log("mutated");
  console.log(lookup.get(first) + ":" + first.value + ":" + initialized);
}
