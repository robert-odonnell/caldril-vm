// A program without the clock may not time its own work with a sleeping task.
let done = false;
let count = 0;
setTimeout(() => { done = true; }, 20);
function finished(): boolean { return done; }
while (!finished()) {
  count++;
  await Promise.resolve();
}
console.log(count);
