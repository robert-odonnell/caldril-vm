import { readAllText, writeAllText } from "Caldril.TypeScript.Runtime/fs.ts";

writeAllText("nested/output.html", readAllText("nested/input.txt"));
