function mark(n: number): number { console.log(n); return n; }
function argument(tag: number, n: number): number { console.log(tag); return n; }

class A {
    n: number = mark(1);
    constructor(n: number) { this.n = mark(n); }
}
class B extends A {
    k: number = mark(3);
    constructor(n: number) { super(argument(12, n + 1)); this.k = mark(this.n + 2); }
}
class C extends B {
    m: number = mark(5);
    constructor(n: number) { super(argument(11, n)); this.m = mark(this.k + 2); }
}

const base = new C(argument(10, 1));
let value = base.m;
const add = (): void => { value += 1; };
const read = (): number => value;
add();
console.log(read());
value = 20;
console.log(read());
const counter = (): (() => number) => { let n = value; return () => ++n; };
const next = counter();
console.log(next(), next(), counter()(), value);
const member = (): number => ++base.m;
console.log(member(), member(), base.m);
