// INTRINSIC-010, TypeScript profile section 5.
function roundTrip(text: string): string {
  const parsed: unknown = JSON.parse(text);
  if (typeof parsed === "function" || typeof parsed === "symbol" || parsed === undefined) throw new Error("not a JSON value");
  return JSON.stringify(parsed);
}
console.log(roundTrip('{"2":2,"1":1,"y":"\\u00e9","z":[-0,1e400,null],"y":"😀","__proto__":false}'));
console.log(JSON.stringify({ first: 1e-6, "2": ["\b", "\n"], "01": 1e-7, "1": true, last: undefined }));
const zero = JSON.parse("-0");
if (typeof zero === "number") console.log(1 / zero === -Infinity);
try { JSON.parse("[1,]"); }
catch (error) { console.log(error instanceof SyntaxError); }
const cycle: JsonValue[] = [];
cycle.push(cycle);
try { JSON.stringify(cycle); }
catch (error) { console.log(error instanceof TypeError); }
console.log(roundTrip('{"abc":1,"":2,"a":3,"a\\u0000":4,"abc":5,"a":6}'));
console.log(roundTrip('[9007199254740993,5e-324,-1e-400,1.7976931348623157e308]'));
