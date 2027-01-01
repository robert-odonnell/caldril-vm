import { writeAllText } from 'Caldril.TypeScript.Runtime/fs.ts';

const fraction = '1.20';
const whole = '2.00';
const escaped = 'Opérations 🌍 & <x>'.replaceAll('&', '&amp;').replaceAll('<', '&lt;').replaceAll('>', '&gt;');
const rounded = (2.675).toFixed(2);
const values = [1.25];
const alias = values;
const pushedLength = values.push(2.5, ...[3.75, 4.0]);
const emptyLength = values.push();
values.push(...values);
if (alias.length <= 7) throw new Error("missing appended items");
const appended = `${pushedLength}/${emptyLength}/${alias.length}/${alias[0]}/${alias[4]}/${alias[7]}`;
const upper = Math.max(...values);
const lower = Math.min(0.5, ...values);
const norm = Math.hypot(3, ...[4, 12]);
const hugeNorm = (Math.hypot(3e200, 4e200) / 1e200).toFixed(12);
const tinyNorm = (Math.hypot(3e-200, 4e-200) / 1e-200).toFixed(12);
const positiveZero = 1.0 / Math.max(-0.0, 0.0) > 0;
const negativeZero = 1.0 / Math.min(0.0, -0.0) < 0;
const absolute = Math.abs(-4.25);
const inferredIntegers = [2, 17, 3];
const inferredMaximum = Math.max(...inferredIntegers);
const math = `${upper}/${lower}/${norm}/${hugeNorm}/${tinyNorm}/${positiveZero}/${negativeZero}/${absolute}/${inferredMaximum}`;
class Completion { count: number = 0; }
async function complete(state: Completion): Promise<void> { state.count++; }
async function optionalNumber(present: boolean): Promise<number | null> {
  return present ? 2.675 : null;
}
const completion = new Completion();
await complete(completion);
const optionalPresent = await optionalNumber(true);
const optionalAbsent = await optionalNumber(false);
if (optionalPresent === null) throw new Error("missing result");
const asyncResults = `${completion.count}/${optionalPresent.toFixed(2)}/${optionalAbsent === null}`;
const numberSamples: number[] = [1000000000000000128, 1e20, 1e21, 1e-6, 1e-7, 5e-324, 1.7976931348623157e308, -0.0, 0.0 / 0.0, 1.0 / 0.0, -1.0 / 0.0];
const numberStrings = numberSamples.map(value => value === 0 && 1 / value < 0 ? '-0' : String(value)).join('|');
const unaryMath = `${Math.asin(0.5).toFixed(10)}/${Math.tan(0.5).toFixed(10)}/${Math.ceil(1.1)}`;
writeAllText('generated.md', `# ${fraction} ${whole}\n${rounded}\n${appended}\n${math}\n${asyncResults}\n${numberStrings}\n${unaryMath}\n`);
writeAllText('generated.html', `<p>${escaped}</p>\n`);
