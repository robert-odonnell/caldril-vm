const allowedOperations = new Set<string>();
allowedOperations.add("read");
allowedOperations.add("inspect");
const operation = "read";
if (!allowedOperations.has(operation)) throw new Error("operation denied");
