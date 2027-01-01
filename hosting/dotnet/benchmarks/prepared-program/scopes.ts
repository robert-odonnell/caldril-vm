import { IDecision, IRequest } from "ScopeFacade/facade.ts";

function evaluate(operationId: string, scopes: readonly string[]): IDecision {
  if (operationId === "createOrder" && !scopes.includes("orders.write")) {
    return IDecision.deny("required-business-scope");
  }
  return IDecision.allow();
}

export function check(): IDecision {
  return evaluate(IRequest.operationId(), IRequest.scopes());
}
