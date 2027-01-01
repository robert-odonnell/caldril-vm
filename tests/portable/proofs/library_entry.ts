// spec: CONTRACT-HOST-004(9). The export needs this file and the one it imports, and no other.
import { names } from "./library_entry_state";
let calls = 0;
names.push("own");

export function verify(): void {
  console.log(++calls + ":" + names.join());
}
