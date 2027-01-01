import { Parts, Empty } from "ProvisionTokens/tokens.ts";
interface Item { get(): number; }
function read(instance: Item): number { return instance.get(); }
const found = providers(Parts);
if (found.count() !== 2 || providers(Empty).count() !== 0) throw new Error("count");
let index = 0;
for (const provider of found) {
    const key = provider.key();
    const selected = found.get(ProviderKey.fromText(key.moduleName(), key.digest(), key.typeName()));
    if (!selected.key().equals(found.at(index).key())) throw new Error("order");
    console.log(key.toString());
    const instance = selected.create();
    if (read(instance) !== (index === 0 ? 7 : 1)) throw new Error("create");
    if (index === 0 && (read(instance) !== 8 || read(selected.create()) !== 7)) throw new Error("fresh");
    index++;
}
// TypeScript profile §6. Only the three strings can cross into the child.
const first = found.at(0).key();
const moduleName = first.moduleName(), digest = first.digest(), typeName = first.typeName();
const child = runIsolated(() => String(read(providers(Parts).get(ProviderKey.fromText(moduleName, digest, typeName)).create())));
if (child !== "7") throw new Error("child");
