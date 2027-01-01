// File mounting and collection for the browser's existing standard FS service.
// Mount names are confined to the run root; guest fs authority is service-wide.
export function relativeFilePath(path, label = 'file') {
    if (typeof path !== 'string' || path.length === 0 ||
        path.includes('\\') || path.includes('\0') || path.includes(':') ||
        path.split('/').some(part => part === '' || part === '.' || part === '..'))
        throw new Error(`Invalid ${label} path: ${JSON.stringify(path)}. Expected a relative slash-separated path without dot segments.`);
    return path;
}

export function ensureDirectory(fs, path) {
    // mkdirTree reports a file in the directory's place instead of ignoring it.
    fs.mkdirTree(path);
}

export function mountFile(fs, root, name, bytes) {
    const path = `${root}/${relativeFilePath(name)}`;
    ensureDirectory(fs, path.slice(0, path.lastIndexOf('/')));
    fs.writeFile(path, bytes);
}

export function collectFiles(fs, root, excluded = new Set()) {
    const files = {};
    function visit(directory, prefix) {
        for (const name of fs.readdir(directory).sort()) {
            if (name === '.' || name === '..') continue;
            const relative = prefix + name;
            if (excluded.has(relative)) continue;
            const path = `${directory}/${name}`;
            const mode = fs.lstat(path).mode;
            // Do not follow guest-created links outside the captured tree or
            // loop through links to its ancestors. Devices have no file output.
            if (fs.isDir(mode)) visit(path, `${relative}/`);
            else if (fs.isFile(mode))
                Object.defineProperty(files, relative, {
                    value: fs.readFile(path), enumerable: true, configurable: true,
                });
        }
    }
    visit(root, '');
    return files;
}
