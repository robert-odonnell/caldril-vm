import { verify } from "./library_entry";
import { names } from "./library_entry_state";
names.push("other");

export function other(): void { verify(); }
