// A loader fuzzer seed (engineering/vm-loader-hardening.html): a program that
// imports a TypeScript object so a shape, a class and module state cross
// a library boundary in the linked image.
import { Length, type Measure, createdCount, scale, total } from "Units/length.ts";

const a = Length.of(2);
const b = Length.of(3).plus(a);
const foot: Measure = { unit: "ft", value: 1 };
const sum = total([a, b, scale(foot, 6)]);
if (sum !== 13 || createdCount() !== 2) throw new Error(`the app seed computed ${sum}`);
console.log(`app ${sum}`);
