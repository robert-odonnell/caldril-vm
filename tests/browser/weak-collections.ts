class Key {
    constructor(public id: number) {}
}

function attach(table: WeakMap<Key, number[]>, id: number): void {
    const key = new Key(id);
    table.set(key, new Array<number>(64).fill(id));
}

const table = new WeakMap<Key, number[]>();
const retained = new Key(-1);
table.set(retained, [42]);
for (let index = 0; index < 16000; index++)
    attach(table, index);

const value = table.get(retained);
if (value === undefined || value.length === 0) throw new Error("lost a live key");
console.log(value[0], table.has(new Key(1)));
