// The Caldril VM in a worker (HOST-WASM-STEP).
//
// The step profile keeps a page responsive by handing the event loop back
// between steps, but it is still the page's event loop: a program that polls
// for input is runnable work competing with the document that draws it. A
// worker has an event loop of its own, so the drive runs there and the page
// is left to do nothing but draw.
//
// Nothing about the host changes. This module loads the same
// ./caldril-runtime.js and calls the same verbs; what crosses the thread is
// messages, and ./caldril-runtime.js's loadRillRuntimeInWorker is the other end
// of them. The protocol is one run at a time:
//
//   page -> worker   load, run, input, endInput, shutdown
//   worker -> page   ready, output, errorOutput, progress, ended, failed
//
// A run lasts as long as the program does, so `input` arrives while `run` is
// still being awaited. That works because the drive yields to this worker's
// event loop between steps, which is when a message waiting there is
// delivered.

import { loadRillRuntime } from './caldril-runtime.js';

let runtime = null;

self.onmessage = async (event) => {
    const message = event.data;
    try {
        switch (message.kind) {
            case 'load':
                runtime = await loadRillRuntime(message.options ?? {});
                self.postMessage({ kind: 'ready' });
                break;

            case 'run': {
                const { id, module, options, progress, traps } = message;
                const result = await runtime.run(module, {
                    ...options,
                    onErrorOutput: (text) => self.postMessage({ kind: 'errorOutput', id, text }),
                    onOutput: (text) => self.postMessage({ kind: 'output', id, text }),
                    onTrap: traps ? (record) => self.postMessage({ kind: 'trap', id, record }) : undefined,
                    // A step happens many times a second, so this is reported
                    // only to a caller that asked; otherwise it would be a
                    // message a second thread sends for nobody to read.
                    onProgress: progress
                        ? ({ steps }) => self.postMessage({ kind: 'progress', id, steps })
                        : undefined,
                });
                self.postMessage({ kind: 'ended', id, result });
                break;
            }

            // Input and the two ways to stop are told, not asked: they carry
            // no reply, and a program that has already ended ignores them.
            case 'input':
                runtime?.writeInput(message.text);
                break;

            case 'endInput':
                runtime?.endInput();
                break;

            case 'shutdown':
                runtime?.requestShutdown();
                break;

            default:
                throw new Error(`The Caldril worker does not know '${message.kind}'.`);
        }
    } catch (failure) {
        // An Error does not survive being posted, so what crosses is what the
        // page can show.
        self.postMessage({
            kind: 'failed',
            id: message.id,
            message: failure?.stack ?? failure?.message ?? String(failure),
        });
    }
};
