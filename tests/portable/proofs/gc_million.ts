// A million small objects. Each list of a thousand is dropped, so collection keeps the heap within its budget.
class Node { constructor(readonly value: number, readonly next: Node | null) {} }

let kept: Node | null = null;
for (let i = 0; i < 1000000; i++) kept = i % 1000 === 0 ? null : new Node(i, kept);
console.log(kept === null ? "nothing" : "built");
