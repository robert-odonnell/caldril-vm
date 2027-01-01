export interface Generator { get(): number; }
export const Parts: Provision<Generator> = Symbol("parts");
export const Empty: Provision<Generator> = Symbol("empty");
export const Service = Symbol("service");
