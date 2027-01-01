import { Parts, type Generator } from "ProvisionTokens/tokens.ts";
class Base {
    constructor(public value: number) {}
    read(): number { return this.value; }
}
export class Plate extends Base implements Generator {
    constructor() { super(1); }
    get(): number { return this.read(); }
}
export const Shared = Symbol("shared");
export const Extra: Provision<Generator> = Symbol("extra");
provide(Parts, Plate);
