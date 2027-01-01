// spec: CONTRACT-HOST-012(1), CONTRACT-HOST-012(2)
class Cell {
  value: number;
  constructor(value: number) { this.value = value; }
}

function initialize(): number {
  const cells: Cell[] = [];
  for (let i = 0; i < 1100; i++) {
    cells.push(new Cell(i));
  }
  return cells.length;
}

const length = initialize();
export function result(): number { return length; }
