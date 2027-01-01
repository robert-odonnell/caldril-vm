import { PageServiceBridge } from './caldril-service-bridge.js';
import { collectFiles, ensureDirectory, mountFile, relativeFilePath } from './caldril-files.js';

/**
 * @typedef {object} RillSourceSpan Module-supplied debug information for a half-open source span.
 * @property {string} file
 * @property {number} start UTF-8 byte offset.
 * @property {number} end UTF-8 byte offset.
 */

/**
 * @typedef {object} RillTrapFrame
 * @property {string} module
 * @property {string} function
 * @property {number} pc
 * @property {RillSourceSpan|null} source
 * @property {{pc: number, source: RillSourceSpan|null}|null} resume The continuation of an async join, or of a caller still waiting on a handoff (VM-DIAG-007(4), CONTRACT-HOST-004(7)). Null for any other frame.
 */

/**
 * @typedef {object} RillLoadDetails
 * @property {string} code
 * @property {'decode'|'link'|'verify'} stage
 * @property {string} [module]
 * @property {string} [origin]
 * @property {string} message
 * @property {Record<string, string>} [data]
 */

/**
 * @typedef {object} RillTrapDetails
 * @property {string} [name]
 * @property {number} [code]
 * @property {string} [message]
 * @property {number|null} [joined]
 * @property {RillTrapFrame[]} frames Innermost first.
 * @property {boolean} truncated
 */

/**
 * @typedef {RillTrapDetails & {type: 'trap', isolate: number, parent: number|null}} RillTrapRecord
 */

// The browser-side face of the Caldril VM (HOST-WASM-STEP).
//
// `caldril-vm.js` is a host that drives the machine rather than being handed a
// thread: it prepares a program, and this module steps it from the page's own
// event loop. That is what keeps the page responsive while a program runs,
// lets an asynchronous host service complete between steps, and lets isolates
// share the one thread there is.
//
// A page is also the program's console. Output is taken byte for byte as the
// program wrote it, so a prompt with no newline after it appears when it is
// written rather than when the next line ends, and input is whatever the page
// hands over with `writeInput` - a text box is standard input here.

const TOOLCHAIN_DIRECTORY = '/caldril/std';
const RUN_DIRECTORY = '/run';

// Instruction boundaries per step. Large enough that the per-step overhead is
// noise, small enough that a step fits comfortably inside one frame.
const DEFAULT_BUDGET = 50000;

// Steps that wrote nothing before an interactive run starts pausing between
// them. A handful, so that a program still working is not slowed by the first
// quiet moment, and one waiting for a person stops burning the processor.
const QUIET_STEPS = 4;

// Drive states, matching rill_drive_state in caldril/caldril_host.h.
const IDLE = 1;
const BLOCKED = 2;
const EXITED = 3;
const EXHAUSTED = 4;

/**
 * Loads the runtime.
 *
 * @param {object} [options]
 * @param {string} [options.moduleUrl] URL of `caldril-vm.js`. Defaults to
 *   `./caldril-vm.js` beside this module.
 * The modules a program references, the TypeScript runtime library among them,
 * come with each run, in `references` or `moduleFiles`.
 * @returns {Promise<RillRuntime>}
 */
export async function loadRillRuntime(options = {}) {
    const moduleUrl = new URL(options.moduleUrl ?? './caldril-vm.js', import.meta.url);

    const { default: createRillVm } = await import(moduleUrl.href);
    // The program's own output arrives through the console, not through
    // Emscripten's stdout; what turns up here is whatever the module itself
    // says, which is a line at a time.
    const output = [];
    const error = [];
    const vm = await createRillVm({
        noInitialRun: true,
        // Said rather than worked out, because where the module thinks it is
        // depends on which thread loaded it.
        locateFile: (path) => new URL(path, moduleUrl).href,
        print: (line) => output.push(`${line}\n`),
        printErr: (line) => error.push(`${line}\n`),
    });

    makeDirectory(vm, '/caldril');
    makeDirectory(vm, TOOLCHAIN_DIRECTORY);
    makeDirectory(vm, RUN_DIRECTORY);

    return new RillRuntime(vm, output, error);
}

/**
 * Loads the runtime into a worker and returns the page's end of it.
 *
 * The drive then runs on a thread of its own, so a program that polls for
 * input is no longer competing with the document for the event loop that
 * draws it. What comes back answers the same verbs as {@link RillRuntime},
 * over messages rather than calls: `run` resolves when the program ends,
 * `writeInput` and `endInput` are delivered to a program already running, and
 * `requestShutdown` asks it to stop.
 *
 * The callbacks in `run`'s options cannot cross a thread, so they are kept
 * here and called with what the worker reports.
 *
 * @param {object} [options]
 * @param {string} [options.workerUrl] URL of `caldril-worker.js`. Defaults to
 *   `./caldril-worker.js` beside this module.
 * @param {string} [options.moduleUrl] Passed on to the runtime in the worker.
 * @returns {Promise<WorkerRillRuntime>}
 */
export async function loadRillRuntimeInWorker(options = {}) {
    const workerUrl = new URL(options.workerUrl ?? './caldril-worker.js', import.meta.url);
    const worker = new Worker(workerUrl, { type: 'module' });
    const runtime = new WorkerRillRuntime(worker);
    await runtime.ready({ moduleUrl: options.moduleUrl });
    return runtime;
}

/** The page's end of a runtime running in a worker. */
export class WorkerRillRuntime {
    #worker;
    #runs = 0;
    // The run in flight, and the callbacks that belong to it: one run at a
    // time, as RillRuntime itself allows.
    #pending = null;
    #loaded;

    constructor(worker) {
        this.#worker = worker;
        this.#worker.onmessage = (event) => this.#receive(event.data);
        this.#worker.onerror = (event) => {
            const failure = new Error(
                `The Caldril worker failed: ${event.message ?? 'no reason given'}`);
            this.#loaded?.reject(failure);
            this.#settle(failure);
        };
    }

    /** Resolves once the runtime in the worker has loaded. */
    ready(options) {
        return new Promise((resolve, reject) => {
            this.#loaded = { resolve, reject };
            this.#worker.postMessage({ kind: 'load', options });
        });
    }

    /** As {@link RillRuntime#run}, with the drive on the worker's thread. */
    run(moduleBytes, options = {}) {
        if (this.#pending)
            throw new Error('This runtime is already running a program.');

        const { onOutput, onErrorOutput, onProgress, onTrap, ...rest } = options;
        const id = this.#runs++;
        return new Promise((resolve, reject) => {
            this.#pending = { id, resolve, reject, onOutput, onErrorOutput, onProgress, onTrap };
            this.#worker.postMessage({
                kind: 'run',
                id,
                module: moduleBytes,
                options: rest,
                // Whether the steps are worth reporting: the worker would
                // otherwise send one message per step to nobody.
                progress: onProgress !== undefined,
                traps: onTrap !== undefined,
            });
        });
    }

    /** As {@link RillRuntime#writeInput}. */
    writeInput(text) {
        this.#worker.postMessage({ kind: 'input', text });
    }

    /** As {@link RillRuntime#endInput}. */
    endInput() {
        this.#worker.postMessage({ kind: 'endInput' });
    }

    /** As {@link RillRuntime#requestShutdown}. */
    requestShutdown() {
        this.#worker.postMessage({ kind: 'shutdown' });
    }

    /** Ends the worker. Anything it was running stops where it stands. */
    terminate() {
        this.#worker.terminate();
        this.#settle(new Error('The Caldril worker was ended.'));
    }

    #receive(message) {
        switch (message.kind) {
            case 'ready':
                this.#loaded?.resolve(this);
                this.#loaded = null;
                return;
            case 'errorOutput':
                this.#pending?.onErrorOutput?.(message.text);
                return;
            case 'output':
                this.#pending?.onOutput?.(message.text);
                return;
            case 'trap':
                this.#pending?.onTrap?.(message.record);
                return;
            case 'progress':
                this.#pending?.onProgress?.({ steps: message.steps });
                return;
            case 'ended': {
                const pending = this.#pending;
                this.#pending = null;
                pending?.resolve(message.result);
                return;
            }
            case 'failed': {
                const failure = new Error(message.message);
                if (this.#loaded) {
                    this.#loaded.reject(failure);
                    this.#loaded = null;
                    return;
                }
                this.#settle(failure);
                return;
            }
            default:
                return;
        }
    }

    #settle(failure) {
        const pending = this.#pending;
        this.#pending = null;
        pending?.reject(failure);
    }
}

export class RillRuntime {
    #vm;
    #output;
    #error;
    #runs = 0;
    #running = false;
    #open;
    #allow;
    #step;
    #exitCode;
    #instructions;
    #report;
    #trapDetails;
    #enableTrapStream;
    #loadDetails;
    #diagnostic;
    #shutdown;
    #close;
    #deadlineMs;
    #takeConsoleChunk;
    #outputData;
    #outputLength;
    #pushInput;
    #endInput;
    #declareService;
    #declareWaiting;
    #grantService;
    #queuedInput = [];
    #queuedEnd = false;

    constructor(vm, output, error) {
        this.#vm = vm;
        this.#output = output;
        this.#error = error;
        this.#open = vm.cwrap('rill_browser_open', 'number', ['string', 'string', 'string']);
        this.#allow = vm.cwrap('rill_browser_allow', 'number', ['string']);
        this.#step = vm.cwrap('rill_browser_step', 'number', ['number']);
        this.#deadlineMs = vm.cwrap('rill_browser_deadline_ms', 'number', []);
        this.#instructions = vm.cwrap('rill_browser_instructions', 'string', []);
        this.#exitCode = vm.cwrap('rill_browser_exit_code', 'number', []);
        this.#report = vm.cwrap('rill_browser_report', 'string', []);
        if (typeof vm._rill_browser_trap_details === 'function') {
            const abi = vm._rill_abi_version();
            if ((abi >>> 16) === 5)
                this.#trapDetails = vm.cwrap('rill_browser_trap_details', 'string', []);
        }
        if (typeof vm._rill_browser_enable_trap_stream === 'function') {
            this.#enableTrapStream = vm.cwrap('rill_browser_enable_trap_stream', null, []);
        }
        if (typeof vm._rill_browser_load_details === 'function' &&
            (vm._rill_abi_version() >>> 16) === 5 &&
            typeof vm._rill_has_feature === 'function' &&
            vm.ccall('rill_has_feature', 'number', ['string'], ['load-details']))
            this.#loadDetails = vm.cwrap('rill_browser_load_details', 'string', []);
        this.#diagnostic = vm.cwrap('rill_browser_diagnostic', 'string', []);
        this.#shutdown = vm.cwrap('rill_browser_request_shutdown', null, []);
        this.#close = vm.cwrap('rill_browser_close', null, []);
        if (typeof vm._rill_browser_take_console_chunk === 'function') {
            this.#takeConsoleChunk = vm.cwrap('rill_browser_take_console_chunk', 'number', []);
        } else {
            // CONTRACT-SERVICE-004(11): a v2 VM still binds older clients and owns version refusal.
            const takeStdout = vm.cwrap('rill_browser_take_output', null, []);
            this.#takeConsoleChunk = () => {
                takeStdout();
                return this.#outputLength() ? 1 : 0;
            };
        }
        this.#outputData = vm.cwrap('rill_browser_output_data', 'number', []);
        this.#outputLength = vm.cwrap('rill_browser_output_length', 'number', []);
        this.#pushInput = vm.cwrap('rill_browser_push_input', 'number',
            ['array', 'number']);
        this.#endInput = vm.cwrap('rill_browser_end_input', 'number', []);
        this.#grantService = vm.cwrap('rill_browser_grant_service', 'number', ['number', 'number']);
        this.#declareService = vm.cwrap('rill_browser_declare_service', 'number',
            ['number', 'number', 'number', 'number', 'array', 'number']);
        this.#declareWaiting = vm.cwrap('rill_browser_declare_waiting_operation', 'number',
            ['number', 'number']);
    }

    /**
     * Declares the world services this run's program may call, each answered
     * by a JavaScript module in the bundle (CONTRACT-SERVICE-004).
     *
     * A service is registered with the machine before it begins, and answered
     * asynchronously afterwards: a module may return response bytes or a
     * promise for them. Completions are drained between machine steps. The
     * modules are imported here rather than handed in because a function does
     * not survive being posted to a worker, and this runs in the worker.
     *
     * Each module exports `contract` - the kind, identity, version, rights
     * domain and operations - and `dispatch(op, request)` returning the
     * response bytes, or `{ error }` to answer with one of its contract's
     * error codes.
     *
     * A request holds its isolate's turn until the page answers. An operation
     * with `waits: true` lets the isolate's other fibers run meanwhile, which
     * one whose answer depends on such a fiber needs (CONTRACT-SERVICE-004(15)).
     */
    async #declareServices(services) {
        const answering = new Map();
        for (const service of services) {
            const module = await import(service.module);
            const contract = module.contract;
            const operations = new Uint32Array(contract.operations.length * 2);
            contract.operations.forEach((operation, index) => {
                operations[index * 2] = operation.op;
                operations[index * 2 + 1] = operation.rights;
            });

            if (this.#declareService(
                    contract.kind, contract.contractId, contract.version,
                    contract.rightsDomain, new Uint8Array(operations.buffer),
                    contract.operations.length) !== 0) {
                throw new Error(`could not declare service ${contract.kind}: ${this.#diagnostic()}`);
            }
            for (const operation of contract.operations) {
                if (operation.waits && this.#declareWaiting(contract.kind, operation.op) !== 0)
                    throw new Error(`could not declare service ${contract.kind}: ${this.#diagnostic()}`);
            }
            const rights = service.rights ?? 0;
            if (!Number.isInteger(rights) || rights < 0 || rights > 0xffffffff ||
                this.#grantService(contract.kind, rights) !== 0)
                throw new Error(`invalid grant for service ${contract.kind}: ${this.#diagnostic()}`);
            answering.set(contract.kind, module.dispatch);
        }

        // What the host calls from inside a step. Returning undefined is how
        // a kind nobody answers is reported, which the host turns into the
        // contract's Unhandled code rather than dropping the request.
        this.#vm.rillServiceBridge = new PageServiceBridge((kind, op, request) => {
            const dispatch = answering.get(kind);
            return dispatch ? dispatch(op, request) : undefined;
        });
    }

    /** The directory a run's `references` are written to. */
    get toolchainDirectory() {
        return TOOLCHAIN_DIRECTORY;
    }

    /**
     * Runs one RMOD v7 module, stepping it from the event loop so the page
     * stays responsive and a paused program does not block the tab.
     *
     * Each run gets its own file root. The standard file system is in memory;
     * an fs grant covers that VM's filesystem, not just the run's root.
     * No standard services are granted by default; pass `allow` explicitly.
     * Page service authority is always explicit in each service's `rights`.
     *
     * @param {Uint8Array} moduleBytes The module to run.
     * @param {object} [options]
     * @param {{module: string, rights?: number}[]} [options.services] Page service modules.
     *   Registration grants no rights; set the rights bitmask explicitly.
     * @param {string|string[]} [options.allow] The `--allow` values, read
     *   exactly as the command-line hosts read them (SERVICE-IO-009, HOST-WASM-STEP): a string
     *   is one value, e.g. `'console:write'`, `'fs:read,write'` or `'all'`, and
     *   an array is several, which accumulate. `''` or `[]` grants no standard
     *   service authority (VM-CAP-001). A value the grammar refuses is a usage
     *   error: the run ends before the module is read, with exit code 2 and
     *   `error: <why>` as its error, as the command line's does.
     * @param {bigint|number} [options.wallMs] Fix UTC time for this run in signed
     *   milliseconds since 1970. The program still needs clock:invoke.
     * @param {bigint|number} [options.seed] The seed of the run's random numbers
     *   (Math.random), from 0 to 2^64 - 1, as caldril-run's --seed takes it (TS-TEXT-009).
     *   The same seed gives the same numbers. There is no default: a program that
     *   asks for a random number in a run with no seed traps. For other numbers in
     *   each run, pass `crypto.getRandomValues(new BigUint64Array(1))[0]`.
     * @param {Record<string, string|Uint8Array>} [options.files] Files placed
     *   under the run root before the run, using relative slash-separated paths.
     *   Parent directories are created. Absolute paths and dot segments are rejected.
     * @param {string} [options.workingDirectory] Relative directory under the
     *   run root to create and use as cwd. Defaults to the run root. Returned
     *   files always use paths relative to the run root, including nested files.
     * @param {Record<string, Uint8Array>} [options.references] Extra modules,
     *   written beside the toolchain so references resolve.
     * @param {{label: string, bytes: Uint8Array}[]} [options.moduleFiles] Complete list
     *   of dependencies for explicit file loading. Supplying even an empty list
     *   disables directory lookup. Every label is used in diagnostics only.
     * @param {string} [options.moduleLabel] Diagnostic label for the entry file
     *   when using moduleFiles. Defaults to the entry file name.
     * @param {string} [options.moduleName] Names the module file, which is how
     *   a trap report spells it. Defaults to `Main`.
     * @param {number} [options.budget] Units per step (HOST-STEP-002): an
     *   instruction is one, an intrinsic or an instruction whose work grows
     *   with an operand more.
     * @param {number} [options.maxInstructions] Units the run may be charged
     *   for all contexts, as caldril-run's --max-instructions counts them (VM-DIAG-014).
     *   The VM settles owed work at the limit and then
     *   stops with exit code 3 and the error `instruction budget N exhausted
     *   at C`.
     * @param {(progress: {steps: number}) => void} [options.onProgress] Called
     *   between steps, so a caller can show that a long run is still going.
     * @param {(record: RillTrapRecord) => void} [options.onTrap] Receives isolate traps between steps when supported.
     * @param {(text: string) => void} [options.onErrorOutput] Program stderr, also returned in `error`.
     * @param {(text: string) => void} [options.onOutput] Called with each
     *   piece of the program's output as it is written, so a page can draw a
     *   prompt before the line it prompts for is typed. The same text is in
     *   the result's `output`.
     * @param {number} [options.idleSleepMs] How long the page may pause
     *   between steps once the program has gone quiet. A program waiting for
     *   someone to type is runnable and getting nothing done, and only its
     *   caller knows to expect that, so an interactive run asks for a pause
     *   and a computing one leaves this at 0.
     * @param {{module: string, name: string}} [options.providerToken]
     *   List the linked providers for this provision token before stepping.
     * @returns {Promise<{exitCode: number, output: string, error: string, files: Record<string, Uint8Array>, steps: number, instructions: string, trapDetails?: RillTrapDetails, loadDetails?: RillLoadDetails, providers?: {module: string, digest: string, type: string}[]}>}
     */
    async run(moduleBytes, options = {}) {
        if (this.#running)
            throw new Error('This runtime is already running a program.');
        this.#running = true;
        try {
            return await this.#runOnce(moduleBytes, options);
        } finally {
            this.#close();
            this.#vm.rillServiceBridge?.clear();
            this.#running = false;
        }
    }

    /**
     * Ask a running program to stop; its run settles as shut down. A second
     * request also ends the service requests its cleanup is waiting on.
     */
    requestShutdown() {
        this.#shutdown();
    }

    /**
     * Hands the program input, as typing at a terminal would. A program
     * reading a line waits for the line ending, so a page sending what
     * someone typed sends the newline too.
     *
     * Input given before a run starts is kept and handed over when it does,
     * so a page need not disable its text box until the program is ready.
     *
     * @param {string|Uint8Array} text
     */
    writeInput(text) {
        const bytes = asBytes(text);
        if (this.#running)
            this.#pushInput(bytes, bytes.length);
        else
            this.#queuedInput.push(bytes);
    }

    /**
     * Says that is the last of the input. A program polling for more then
     * reads end of input rather than nothing yet, which is how it learns to
     * stop waiting.
     */
    endInput() {
        if (this.#running)
            this.#endInput();
        else
            this.#queuedEnd = true;
    }

    /** Lists the providers on the currently linked machine in canonical order. */
    providers(tokenModule, tokenName) {
        const vm = this.#vm;
        const abi = vm._rill_abi_version();
        if ((abi >>> 16) !== 5 ||
            typeof vm._rill_machine_providers !== 'function' ||
            !vm.ccall('rill_has_feature', 'number', ['string'], ['provisions']))
            throw new Error('The Host ABI lacks the provisions feature.');
        if ([tokenModule, tokenName].some(value => typeof value !== 'string' || !value || value.includes('\0')))
            throw new TypeError('A token identity requires nonempty strings without NUL.');
        const machine = vm._rill_browser_current_machine();
        if (!machine)
            throw new Error('No linked Caldril program is open.');
        const length = vm._malloc(4);
        let buffer = 0;
        if (!length)
            throw new Error('Unable to allocate a provider-list length slot.');
        const read = (capacity) => vm.ccall('rill_machine_providers', 'number',
            ['number', 'string', 'string', 'number', 'number', 'number'],
            [machine, tokenModule, tokenName, buffer, capacity, length]);
        try {
            const status = read(0);
            if (status !== 5)
                throw new Error(`rill_machine_providers failed (status ${status}).`);
            const capacity = new DataView(vm.HEAPU8.buffer).getUint32(length, true) + 1;
            buffer = vm._malloc(capacity);
            if (!buffer)
                throw new Error('Unable to allocate a provider-list buffer.');
            const result = read(capacity);
            if (result !== 0)
                throw new Error(`rill_machine_providers failed (status ${result}).`);
            return JSON.parse(vm.UTF8ToString(buffer));
        } finally {
            vm._free(buffer);
            vm._free(length);
        }
    }

    #openFiles(files, limit) {
        const vm = this.#vm;
        // wasm32 rill_browser_module_file has three four-byte fields.
        const stride = 12;
        const allocations = [];
        const allocate = (length) => {
            const pointer = vm._malloc(length);
            if (pointer === 0) throw new Error('Unable to allocate module files in the VM.');
            allocations.push(pointer);
            return pointer;
        };
        try {
            const table = allocate(stride * files.length);
            const encoder = new TextEncoder();
            for (const [index, { label, bytes }] of files.entries()) {
                const encoded = encoder.encode(label);
                const labelPointer = allocate(encoded.length + 1);
                const bytesPointer = bytes.length === 0 ? 0 : allocate(bytes.length);
                // Either allocation may have grown wasm memory.
                const heap = vm.HEAPU8;
                heap.set(encoded, labelPointer);
                heap[labelPointer + encoded.length] = 0;
                if (bytes.length !== 0) heap.set(bytes, bytesPointer);
                const file = new DataView(heap.buffer, table + index * stride, stride);
                file.setUint32(0, labelPointer, true);
                file.setUint32(4, bytesPointer, true);
                file.setUint32(8, bytes.length, true);
            }
            return vm.ccall('rill_browser_open_files', 'number',
                ['number', 'number', 'number', 'string', 'string'],
                [table, table + stride, files.length - 1, '', limit]);
        } finally {
            for (const pointer of allocations) vm._free(pointer);
        }
    }

    async #runOnce(moduleBytes, options) {
        // CONTRACT-HOST-006(2): the browser host and VM must share a major version.
        const abi = this.#vm._rill_abi_version();
        if ((abi >>> 16) !== 5) {
            return {
                exitCode: 70,
                output: '',
                error: `caldril-vm: requires caldril_host ABI major 5 (found ${abi >>> 16}.${abi & 0xffff})\n`,
                files: {},
                steps: 0,
                instructions: '0',
            };
        }
        const moduleName = options.moduleName ?? 'Main';
        relativeFilePath(moduleName, 'module');
        if (moduleName.includes('/')) throw new Error('Module names must be simple file names.');
        const moduleFileName = `${moduleName}.rmod`;
        const files = Object.entries(options.files ?? {});
        const references = Object.entries(options.references ?? {});
        const moduleFiles = options.moduleFiles;
        if (moduleFiles !== undefined && (!Array.isArray(moduleFiles) || references.length !== 0))
            throw new Error('moduleFiles requires an array and cannot be combined with references.');
        const explicitFiles = moduleFiles === undefined ? undefined :
            [{ label: options.moduleLabel ?? moduleFileName, bytes: moduleBytes }, ...moduleFiles]
                .map(({ label, bytes }) => {
                    if (typeof label !== 'string' || label.length === 0 || label.includes('\0'))
                        throw new Error('Each module file requires a nonempty label without NUL.');
                    return { label, bytes: asBytes(bytes) };
                });
        // Validate the entire mount request before writing any supplied file.
        for (const [name] of files) {
            relativeFilePath(name);
            if (explicitFiles === undefined && name === moduleFileName)
                throw new Error(`Input file would replace the program module: ${name}`);
        }
        for (const [name] of references) relativeFilePath(name, 'reference');
        const mountedModule = explicitFiles === undefined ? new Set([moduleFileName]) : new Set();
        const allow = options.allow ?? '';
        const allowValues = Array.isArray(allow) ? allow : allow === '' ? [] : [allow];
        for (const value of allowValues)
            if (typeof value !== 'string') throw new Error('Each allow value must be a string.');
        const wall = options.wallMs;
        if (wall !== undefined && typeof wall !== 'bigint' && !Number.isSafeInteger(wall))
            throw new Error('wallMs must be an exact integer.');
        if (wall !== undefined && BigInt.asIntN(64, BigInt(wall)) !== BigInt(wall))
            throw new Error('wallMs must fit in a signed 64-bit integer.');
        const seed = options.seed === undefined ? undefined : asSeed(options.seed);
        const workingDirectory = options.workingDirectory === undefined ? '' :
            relativeFilePath(options.workingDirectory, 'working directory');
        const directory = `${RUN_DIRECTORY}/${this.#runs++}`;
        makeDirectory(this.#vm, directory);

        const modulePath = `${directory}/${moduleFileName}`;
        if (explicitFiles === undefined)
            this.#vm.FS.writeFile(modulePath, asBytes(moduleBytes));
        for (const [name, contents] of files)
            mountFile(this.#vm.FS, directory, name, asBytes(contents));
        for (const [name, contents] of references)
            mountFile(this.#vm.FS, TOOLCHAIN_DIRECTORY, name, asBytes(contents));

        this.#output.length = 0;
        this.#error.length = 0;
        // Decoding is stateful, and a run starts on a character boundary
        // whatever the last one left half-written.
        const streams = [
            { decoder: new TextDecoder(), chunks: this.#output, sink: options.onOutput },
            { decoder: new TextDecoder('utf-8', { ignoreBOM: true }), chunks: this.#error, sink: options.onErrorOutput },
        ];

        // A relative path a program opens resolves against this directory, so
        // what it writes is what the caller reads back.
        const cwd = workingDirectory ? `${directory}/${workingDirectory}` : directory;
        ensureDirectory(this.#vm.FS, cwd);
        this.#vm.FS.chdir(cwd);

        await this.#declareServices(options.services ?? []);

        // The command line reads its options before it reads the module, so a
        // usage error here is reported in place of anything the module would.
        for (const value of allowValues) {
            if (this.#allow(value) !== 0) {
                return {
                    exitCode: 2,
                    output: '',
                    error: `error: ${this.#diagnostic()}\n`,
                    files: {},
                    steps: 0,
                    instructions: '0',
                };
            }
        }
        const limit = options.maxInstructions === undefined ? '' : BigInt(options.maxInstructions).toString();
        if (wall !== undefined)
            this.#vm._rill_browser_fix_wall_ms(Number(BigInt(wall) >> 32n), Number(BigInt(wall) & 0xffffffffn));
        if (seed !== undefined)
            this.#vm._rill_browser_seed_random(Number(seed >> 32n), Number(seed & 0xffffffffn));
        const onTrap = this.#enableTrapStream ? options.onTrap : undefined;
        if (onTrap)
            this.#enableTrapStream();
        const trapDecoder = onTrap && new TextDecoder();
        let opened;
        if (explicitFiles !== undefined)
            opened = this.#openFiles(explicitFiles, limit);
        else if (limit === '')
            opened = this.#open(modulePath, TOOLCHAIN_DIRECTORY, '');
        else
            opened = this.#vm.ccall('rill_browser_open_counted', 'number',
                ['string', 'string', 'string', 'string'], [modulePath, TOOLCHAIN_DIRECTORY, '', limit]);
        if (opened !== 0) {
            const why = this.#diagnostic();
            const loadDetails = this.#loadDetails?.();
            return {
                exitCode: opened === 2 ? 2 : 70,
                output: '',
                error: `caldril-vm: ${why || 'could not prepare the program'}\n`,
                files: {},
                steps: 0,
                instructions: '0',
                ...(loadDetails && { loadDetails: JSON.parse(loadDetails) }),
            };
        }

        const providers = options.providerToken === undefined ? undefined :
            this.providers(options.providerToken.module, options.providerToken.name);

        // Whatever the page typed before the program was there to read it.
        for (const bytes of this.#queuedInput)
            this.#pushInput(bytes, bytes.length);
        this.#queuedInput.length = 0;
        if (this.#queuedEnd) {
            this.#endInput();
            this.#queuedEnd = false;
        }

        const budget = options.budget ?? DEFAULT_BUDGET;
        const idleSleepMs = options.idleSleepMs ?? 0;
        let steps = 0;
        let quiet = 0;
        try {
            for (;;) {
                const state = this.#step(budget);
                steps += 1;
                // Before the break, so the last thing a program printed is
                // drawn whether or not that step was its last.
                const wrote = this.#drainOutput(streams, onTrap, trapDecoder);
                if (state === EXITED)
                    break;
                if (state === EXHAUSTED) {
                    const count = this.#instructions();
                    return {
                        exitCode: 3,
                        output: this.#output.join(''),
                        error: this.#error.join('') + `instruction budget ${limit} exhausted at ${count}\n`,
                        files: collectFiles(this.#vm.FS, directory, mountedModule),
                        steps,
                        instructions: count,
                        ...(providers !== undefined && { providers }),
                    };
                }

                options.onProgress?.({ steps });

                if (state === IDLE) {
                    // The machine is waiting on time, so the page waits with
                    // it rather than spinning.
                    const deadlineMs = this.#deadlineMs();
                    await sleep(deadlineMs < 0 ? 0 : Math.min(deadlineMs, 50));
                    continue;
                }

                // Runnable or blocked on host work: yield to the event loop
                // so a service completion and a repaint can happen. A program
                // polling for input nobody has typed is runnable too, and
                // indistinguishable from one hard at work except that it has
                // gone quiet, so an interactive caller lets the page rest
                // between steps once it has.
                quiet = wrote ? 0 : quiet + 1;
                if (idleSleepMs > 0 && quiet > QUIET_STEPS)
                    await sleep(idleSleepMs);
                else
                    await yieldToEventLoop();
            }

            const exitCode = this.#exitCode();
            const report = this.#report();
            const trapDetails = this.#trapDetails?.();
            if (report)
                this.#error.push(report.endsWith('\n') ? report : report + '\n');
            return {
                exitCode,
                output: this.#output.join(''),
                error: this.#error.join(''),
                files: collectFiles(this.#vm.FS, directory, mountedModule),
                steps,
                instructions: this.#instructions(),
                ...(trapDetails && { trapDetails: JSON.parse(trapDetails) }),
                ...(providers !== undefined && { providers }),
            };
        } finally {
            this.#close();
        }
    }

    /**
     * Takes what the program has written since the last step and decodes it.
     * Returns whether there was anything, which is what tells an interactive
     * run that the program has gone quiet.
     */
    #drainOutput(streams, onTrap, trapDecoder) {
        let wrote = false;
        for (let stream; (stream = this.#takeConsoleChunk()) !== 0;) {
            // Growing the heap replaces its buffer. Decode each chunk before the next take.
            const start = this.#outputData();
            const bytes = this.#vm.HEAPU8.subarray(start, start + this.#outputLength());
            if (stream === 3) {
                if (onTrap) {
                    const record = JSON.parse(trapDecoder.decode(bytes));
                    if (record.type === 'trap')
                        onTrap(record);
                }
                continue;
            }
            const { decoder, chunks, sink } = streams[stream - 1];
            const text = decoder.decode(bytes, { stream: true });
            if (text.length > 0) {
                chunks.push(text);
                sink?.(text);
            }
            wrote = true;
        }
        return wrote;
    }

}

function yieldToEventLoop() {
    // A message task runs after the page has had its chance to paint, and
    // unlike a timer it is not clamped to 4ms.
    return new Promise((resolve) => {
        const channel = new MessageChannel();
        channel.port1.onmessage = () => {
            channel.port1.close();
            resolve();
        };
        channel.port2.postMessage(null);
    });
}

function sleep(ms) {
    return new Promise((resolve) => setTimeout(resolve, ms));
}

function makeDirectory(vm, path) {
    try {
        vm.FS.mkdir(path);
    } catch (failure) {
        // EEXIST is the expected outcome for the toolchain directories on a
        // second call; anything else is worth surfacing.
        if (failure?.errno !== undefined && failure.errno !== 20 && failure.errno !== 17)
            throw failure;
    }
}

function asSeed(value) {
    if (typeof value !== 'bigint' && !Number.isSafeInteger(value))
        throw new Error('The seed must be a bigint or an exact integer.');
    const seed = BigInt(value);
    if (seed < 0n || seed >= 1n << 64n)
        throw new Error('The seed must be from 0 to 2^64 - 1.');
    return seed;
}

function asBytes(contents) {
    if (typeof contents === 'string')
        return new TextEncoder().encode(contents);
    return contents instanceof Uint8Array ? contents : new Uint8Array(contents);
}
