// Map and Set lookups, inserts, deletes and iteration.
const counts = new Map<string, number>();
const seen = new Set<number>();
const words: string[] = [];
for (let i = 0; i < 200; i++)
  words.push("word" + (i * 7919) % 200);
let total = 0;
for (let round = 0; round < 1_000; round++) {
  for (const word of words)
    counts.set(word, (counts.get(word) ?? 0) + 1);
  for (let i = 0; i < 100; i++) {
    const n = (round * 31 + i) % 500;
    if (seen.has(n)) seen.delete(n);
    else seen.add(n);
  }
  if (round % 50 === 0)
    for (const [word, count] of counts)
      total += word.length + count;
}
console.log(total, counts.size, seen.size);
