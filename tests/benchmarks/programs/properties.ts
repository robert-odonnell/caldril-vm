// Property reads and writes through a class and through an interface.
interface Point { x: number; y: number; }
class Body { constructor(public x: number, public y: number, public moves: number) {} }
function lengthOf(p: Point): number { return p.x + p.y; }
const bodies: Body[] = [];
for (let i = 0; i < 100; i++)
  bodies.push(new Body(i, i * 2, 0));
let total = 0;
for (let round = 0; round < 10_000; round++) {
  for (let i = 0; i < bodies.length; i++) {
    const body = bodies[i];
    body.x = body.y - body.x;
    body.moves = body.moves + 1;
    total += lengthOf(body);
  }
}
if (bodies.length <= 7) throw new Error("missing body");
console.log(total, bodies[7].moves);
