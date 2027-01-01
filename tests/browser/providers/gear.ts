import { Parts, type Generator } from "ProvisionTokens/tokens.ts";
class Base {
    constructor(public value: number) {}
    read(): number { return this.value; }
}
export class Gear extends Base implements Generator {
    constructor() { super(7); }
    get(): number { return this.value++; }
}
export const Shared = Symbol("shared");
export const Extra: Provision<Generator> = Symbol("extra");
provide(Parts, Gear);
