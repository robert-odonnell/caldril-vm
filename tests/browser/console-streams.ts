// 03-profile.md §6, SERVICE-IO-001(1). Attempt stderr first to exercise grant refusal.
console.error("first", "Ω");
console.log("one");
console.error();
console.log("two");
console.error("last");
