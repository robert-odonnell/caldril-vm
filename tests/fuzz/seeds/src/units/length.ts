// A loader fuzzer seed (engineering/vm-loader-hardening.html): a TypeScript library.
// The object carries exported classes and functions with shape obligations,
// plus module state initialized before the importing program's.

export interface Measure { readonly unit: string; value: number }

export class Length implements Measure {
  readonly unit = "m";
  value: number;
  constructor(value: number) { this.value = value; }
  plus(other: Length): Length { return new Length(this.value + other.value); }
  static of(value: number): Length { created += 1; return new Length(value); }
}

let created = 0;

export function createdCount(): number { return created; }

export function total(measures: Measure[]): number {
  let sum = 0;
  for (const measure of measures) sum += measure.value;
  return sum;
}

export function scale<T extends Measure>(measure: T, factor: number): T {
  measure.value *= factor;
  return measure;
}
