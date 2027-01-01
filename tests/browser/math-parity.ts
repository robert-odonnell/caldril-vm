// Both VMs run the same compiled program and must print identical results.
// Number formatting is shortest round-trip, so equal lines mean
// equal bits; a zero is spelled with its sign.
function show(name: string, value: number): void {
  if (value === 0) console.log(name + (1 / value < 0 ? ' -0' : ' 0'));
  else console.log(name + ' ' + String(value));
}

const inputs: number[] = [0, -0, 1, -1, 0.5, -0.5, 2.5, -2.5, 1 / 0, -1 / 0, 0 / 0, 5e-324, 1e300, -1e300,
  Math.PI, Math.E, Math.PI * 1e10, 1e22, 0.49999999999999994, 4503599627370495.5];
for (let i = 0; i < 400; i++) {
  inputs.push((i * 7.123456789) % 40 - 20);
  inputs.push(i * 0.005 - 1);
  inputs.push((i * 0.618033988749895) % 1 * 1e6);
}

for (let i = 0; i < inputs.length; i++) {
  const x = inputs[i];
  const y = inputs.at((i * 31 + 7) % inputs.length);
  if (y === undefined) throw new Error("missing operand");
  show('sin', Math.sin(x));
  show('cos', Math.cos(x));
  show('tan', Math.tan(x));
  show('asin', Math.asin(x));
  show('acos', Math.acos(x));
  show('atan', Math.atan(x));
  show('atan2', Math.atan2(x, y));
  show('exp', Math.exp(x));
  show('expm1', Math.expm1(x));
  show('log', Math.log(x));
  show('log2', Math.log2(x));
  show('log10', Math.log10(x));
  show('log1p', Math.log1p(x));
  show('cbrt', Math.cbrt(x));
  show('sinh', Math.sinh(x));
  show('cosh', Math.cosh(x));
  show('tanh', Math.tanh(x));
  show('asinh', Math.asinh(x));
  show('acosh', Math.acosh(x));
  show('atanh', Math.atanh(x));
  show('pow', Math.pow(x, y));
  show('exponent', x ** 0.5);
  show('sqrt', Math.sqrt(x));
  show('hypot', Math.hypot(x, y, 3));
  show('round', Math.round(x));
  show('sign', Math.sign(x));
  show('floor', Math.floor(x));
  show('ceil', Math.ceil(x));
  show('trunc', Math.trunc(x));
  show('remainder', x % y);
  show('max', Math.max(x, y));
  show('min', Math.min(x, y));
  show('abs', Math.abs(x));
}
show('LOG10E', Math.LOG10E);
show('LOG2E', Math.LOG2E);
show('LN10', Math.LN10);
show('SQRT1_2', Math.SQRT1_2);
