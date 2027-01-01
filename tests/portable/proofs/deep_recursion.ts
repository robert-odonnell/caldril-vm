// Recursion without an end stops at the call depth budget.
function f(n: number): number { return n === 0 ? 0 : 1 + f(n - 1); }
console.log(f(100000000));
