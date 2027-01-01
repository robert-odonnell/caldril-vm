/** @namespace Example */

// The benchmark registers only these callbacks, with no grants or services.
/** @library benchmark.scopes */
export declare const IRequest: { operationId(): string; scopes(): readonly string[] };

// The host makes the decision, and nothing here reads one.
/** @library benchmark.scopes */
export interface IDecision { readonly reason: string; }
/** @library benchmark.scopes */
export declare const IDecision: { allow(): IDecision; deny(reason: string): IDecision };
