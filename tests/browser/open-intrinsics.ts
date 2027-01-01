// An ordinary module declares and calls the VM's intrinsics itself.

/** @intrinsic read_json */
declare function read(text: string, dictionary: unknown, mode: number): unknown;
/** @intrinsic render_value */
declare function render(value: unknown, names: unknown, gap: string, style: number, level: number): unknown;
const dictionary: Record<string, unknown> = {};
/** @intrinsic bigint_from_f64 */
declare function bigintFrom(value: number): bigint | undefined;
/** @intrinsic bigint_parse */
declare function bigintParse(text: string, radix: number): number | bigint;
/** @intrinsic bigint_format */
declare function bigintFormat(value: bigint, radix: number): string | undefined;
/** @intrinsic bigint_binary */
declare function bigintBinary(left: bigint, right: bigint, operation: number): bigint | undefined;
/** @intrinsic regex_check */
declare function regexCheck(pattern: string, flags: string): number;
/** @intrinsic regex_match */
declare function regexMatch(pattern: string, flags: string, text: string, start: number, mode: number): number[] | undefined;

const parsed = read('{"b":[1,true],"a":null}', dictionary, 0);
if (!Array.isArray(parsed) || parsed.length === 0) throw new Error("parse");
console.log(render(parsed[0], null, "", 0, 0));
const unread = read("{", dictionary, 0);
console.log(typeof unread === "number" ? unread : "parsed");

const six = bigintFrom(6);
const seven = bigintParse("7", 10);
if (six === undefined || typeof seven === "number") throw new Error("bigint");
const product = bigintBinary(six, seven, 2);
if (product === undefined) throw new Error("product");
console.log(bigintFormat(product, 16), product > six, bigintBinary(six, 0n, 3) === undefined);

const spans = regexMatch("b", "", "abab", 2, 0);
if (spans === undefined || spans.length <= 5) throw new Error("match");
console.log(regexCheck("a+", "") === 0, regexCheck("(", "") === 0, spans[3], spans[4], spans[5]);
