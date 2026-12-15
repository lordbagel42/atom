// Sets up Particle Argon and Xenon boards from the browser: reboots them into
// the Particle bootloader's USB DFU mode over Web Serial, writes the Atom image
// with WebUSB (DfuSe, as `dfu-util -s 0x30000:leave` does), and talks to Atom's
// serial console afterwards. Nothing here touches the page, so it also runs
// under Node with a WebUSB implementation for hardware tests.

export type ParticleBoard = 'argon' | 'xenon';

export const particleBoards: Record<ParticleBoard, { name: string; platformId: number; dfuProduct: number }> = {
    argon: { name: 'Argon', platformId: 12, dfuProduct: 0xd00c },
    xenon: { name: 'Xenon', platformId: 14, dfuProduct: 0xd00e },
};

const particleVendor = 0x2b04;

// Device OS shows up as Particle's own vendor ID, and Atom's firmware as Zephyr's.
export const deviceOsSerialFilter: SerialPortFilter = { usbVendorId: particleVendor };
export const atomSerialFilter: SerialPortFilter = { usbVendorId: 0x2fe3, usbProductId: 0x0004 };

export const dfuFilters: USBDeviceFilter[] = Object.values(particleBoards).map((b) => ({
    vendorId: particleVendor,
    productId: b.dfuProduct,
}));

// Where the bootloader runs the image from, and where its module header sits in it.
export const imageAddress = 0x30000;
const imageEnd = 0xe4000;
const moduleInfoOffset = 0x200;

export function boardForDfu(device: USBDevice): ParticleBoard | null {
    if (device.vendorId !== particleVendor) {
        return null;
    }
    const entry = Object.entries(particleBoards).find(([, b]) => b.dfuProduct === device.productId);
    return entry ? (entry[0] as ParticleBoard) : null;
}

// Refuses an image the board's bootloader would not run, such as a Xenon image
// for an Argon, before anything is erased.
export function checkImage(image: Uint8Array, board: ParticleBoard): void {
    if (image.length < moduleInfoOffset + 16) {
        throw new Error('The firmware image is too short to be an Atom image.');
    }
    const view = new DataView(image.buffer, image.byteOffset, image.byteLength);
    const start = view.getUint32(moduleInfoOffset, true);
    const platform = view.getUint16(moduleInfoOffset + 12, true);
    if (start !== imageAddress) {
        throw new Error(`The image starts at 0x${start.toString(16)}, not 0x${imageAddress.toString(16)}.`);
    }
    if (platform !== particleBoards[board].platformId) {
        throw new Error(`The image is for platform ${platform}, but this board is a ${particleBoards[board].name}.`);
    }
    // Past imageEnd are the board's settings and then Particle's bootloader.
    if (imageAddress + image.length > imageEnd) {
        throw new Error(
            `The image is ${image.length} bytes, more than the ${imageEnd - imageAddress} the board has room for.`,
        );
    }
}

// Device OS and Atom both reboot into the bootloader's DFU mode when the
// console's baud rate is set to 14400.
export async function rebootIntoDfu(port: SerialPort): Promise<void> {
    await port.open({ baudRate: 14400 });
    await sleep(250);
    await port.close();
}

const dfuRequest = { download: 1, getStatus: 3, clearStatus: 4, abort: 6 };
const dfuState = { idle: 2, downloadBusy: 4, downloadIdle: 5, error: 10 };
const dfuseCommand = { setAddress: 0x21, erase: 0x41 };

interface DfuStatus {
    status: number;
    pollTimeout: number;
    state: number;
}

interface Segment {
    start: number;
    pageSize: number;
    pages: number;
    erasable: boolean;
}

// Parses a DfuSe memory layout such as
// "@Internal Flash /0x00000000/1*004Ka,47*004Kg,192*004Kg".
export function parseMemoryLayout(name: string): Segment[] {
    const parts = name.split('/');
    const segments: Segment[] = [];
    for (let i = 1; i + 1 < parts.length; i += 2) {
        let address = parseInt(parts[i], 16);
        for (const group of parts[i + 1].split(',')) {
            const m = group.trim().match(/^(\d+)\*(\d+)\s*([ KM]?)([a-g])$/);
            if (!m) {
                continue;
            }
            const unit = m[3] === 'K' ? 1024 : m[3] === 'M' ? 1024 * 1024 : 1;
            const segment = {
                start: address,
                pages: Number(m[1]),
                pageSize: Number(m[2]) * unit,
                erasable: ((m[4].charCodeAt(0) - 'a'.charCodeAt(0) + 1) & 2) !== 0,
            };
            segments.push(segment);
            address += segment.pages * segment.pageSize;
        }
    }
    return segments;
}

// The pages a write of length bytes at address needs erased first.
export function pagesToErase(segments: Segment[], address: number, length: number): number[] {
    const pages: number[] = [];
    const end = address + length;
    for (const s of segments) {
        for (let p = 0; p < s.pages; p++) {
            const page = s.start + p * s.pageSize;
            if (page + s.pageSize > address && page < end) {
                if (!s.erasable) {
                    throw new Error(`0x${page.toString(16)} is not erasable on this board.`);
                }
                pages.push(page);
            }
        }
    }
    return pages;
}

export interface FlashProgress {
    phase: 'erasing' | 'writing' | 'restarting';
    done: number;
    total: number;
}

// Writes image at imageAddress through the bootloader's DfuSe interface and
// leaves DFU mode, so the board restarts into it.
export async function flashImage(
    device: USBDevice,
    image: Uint8Array,
    onProgress: (progress: FlashProgress) => void = () => {},
): Promise<void> {
    const dfu = await openDfu(device);
    try {
        await dfu.toIdle();
        const pages = pagesToErase(dfu.segments, imageAddress, image.length);
        for (const [i, page] of pages.entries()) {
            await dfu.special(dfuseCommand.erase, page);
            onProgress({ phase: 'erasing', done: i + 1, total: pages.length });
        }
        for (let offset = 0; offset < image.length; offset += dfu.transferSize) {
            const chunk = image.subarray(offset, Math.min(offset + dfu.transferSize, image.length));
            await dfu.special(dfuseCommand.setAddress, imageAddress + offset);
            await dfu.download(2, chunk);
            onProgress({ phase: 'writing', done: offset + chunk.length, total: image.length });
        }
        onProgress({ phase: 'restarting', done: 0, total: 0 });
        await dfu.special(dfuseCommand.setAddress, imageAddress);
        await dfu.leave();
    } finally {
        await device.close().catch(() => {});
    }
}

async function openDfu(device: USBDevice) {
    await device.open();
    if (device.configuration === null) {
        await device.selectConfiguration(1);
    }
    const iface = device.configuration?.interfaces.find((i) =>
        i.alternates.some((a) => a.interfaceClass === 0xfe && a.interfaceSubclass === 0x01),
    );
    if (!iface) {
        throw new Error('This board has no DFU interface. Is it blinking yellow?');
    }
    const alternate = iface.alternates.find((a) => a.alternateSetting === 0) ?? iface.alternates[0];
    await device.claimInterface(iface.interfaceNumber);
    await device.selectAlternateInterface(iface.interfaceNumber, alternate.alternateSetting);

    const index = iface.interfaceNumber;
    const segments = parseMemoryLayout(alternate.interfaceName ?? '');
    if (segments.length === 0) {
        throw new Error('The bootloader did not describe its flash layout.');
    }
    const transferSize = (await readTransferSize(device)) ?? 1024;

    const out = (request: number, value: number, data?: BufferSource) =>
        device.controlTransferOut({ requestType: 'class', recipient: 'interface', request, value, index }, data);

    const status = async (): Promise<DfuStatus> => {
        const result = await device.controlTransferIn(
            { requestType: 'class', recipient: 'interface', request: dfuRequest.getStatus, value: 0, index },
            6,
        );
        if (result.status !== 'ok' || !result.data || result.data.byteLength < 6) {
            throw new Error('The board stopped answering over USB.');
        }
        const d = result.data;
        return {
            status: d.getUint8(0),
            pollTimeout: d.getUint8(1) | (d.getUint8(2) << 8) | (d.getUint8(3) << 16),
            state: d.getUint8(4),
        };
    };

    // Waits out a busy state, as the bootloader asks with its poll timeout.
    const settle = async () => {
        for (;;) {
            const s = await status();
            if (s.state === dfuState.error) {
                throw new Error(`The bootloader reported an error (status ${s.status}).`);
            }
            if (s.state !== dfuState.downloadBusy) {
                return s;
            }
            await sleep(s.pollTimeout);
        }
    };

    const download = async (block: number, data: Uint8Array) => {
        const result = await out(dfuRequest.download, block, data as Uint8Array<ArrayBuffer>);
        if (result.status !== 'ok') {
            throw new Error('The board refused a write.');
        }
        const s = await settle();
        if (s.state !== dfuState.downloadIdle) {
            throw new Error(`The bootloader is in state ${s.state} after a write.`);
        }
    };

    return {
        segments,
        transferSize,
        download,
        async toIdle() {
            let s = await status();
            if (s.state === dfuState.error) {
                await out(dfuRequest.clearStatus, 0);
                s = await status();
            }
            if (s.state !== dfuState.idle) {
                await out(dfuRequest.abort, 0);
            }
        },
        special(command: number, address: number) {
            const cmd = new Uint8Array(5);
            cmd[0] = command;
            new DataView(cmd.buffer).setUint32(1, address, true);
            return download(0, cmd);
        },
        // A zero-length download after the address pointer manifests the
        // image; the board resets and drops off USB, which can fail the status read.
        async leave() {
            await out(dfuRequest.download, 2, new Uint8Array(0));
            await status().catch(() => {});
        },
    };
}

// wTransferSize from the DFU functional descriptor in the configuration descriptor.
async function readTransferSize(device: USBDevice): Promise<number | null> {
    const get = (length: number) =>
        device.controlTransferIn(
            { requestType: 'standard', recipient: 'device', request: 6, value: 0x0200, index: 0 },
            length,
        );
    const head = await get(9);
    if (!head.data || head.data.byteLength < 4) {
        return null;
    }
    const full = await get(head.data.getUint16(2, true));
    const d = full.data;
    if (!d) {
        return null;
    }
    for (let i = 0; i + 1 < d.byteLength; i += d.getUint8(i) || 1) {
        if (d.getUint8(i + 1) === 0x21 && i + 7 <= d.byteLength) {
            return d.getUint16(i + 5, true);
        }
    }
    return null;
}

// Atom's USB serial console, read line by line.
export class SerialConsole {
    private reader: ReadableStreamDefaultReader<Uint8Array> | null = null;
    private buffer = '';
    private waiters: { pattern: RegExp; resolve: (m: RegExpMatchArray) => void }[] = [];
    private closed = false;

    constructor(
        readonly port: SerialPort,
        private readonly onLine: (line: string) => void = () => {},
    ) {}

    async open(): Promise<void> {
        await this.port.open({ baudRate: 115200 });
        this.reader = this.port.readable?.getReader() ?? null;
        void this.pump();
    }

    private async pump() {
        const decoder = new TextDecoder();
        while (this.reader && !this.closed) {
            let chunk: ReadableStreamReadResult<Uint8Array>;
            try {
                chunk = await this.reader.read();
            } catch {
                break;
            }
            if (chunk.done) {
                break;
            }
            this.buffer += decoder.decode(chunk.value, { stream: true });
            let nl: number;
            while ((nl = this.buffer.search(/\r?\n/)) >= 0) {
                // The shell colors nothing (no VT100), but its prompt may lead a line.
                const line = this.buffer.slice(0, nl).replace(/^atom> /, '');
                this.buffer = this.buffer.slice(nl + 1).replace(/^\n/, '');
                if (line.trim()) {
                    this.onLine(line);
                    this.match(line);
                }
            }
        }
        this.closed = true;
    }

    private match(line: string) {
        this.waiters = this.waiters.filter((w) => {
            const m = line.match(w.pattern);
            if (m) {
                w.resolve(m);
            }
            return !m;
        });
    }

    // Resolves with the next line that matches pattern.
    waitFor(pattern: RegExp, timeoutMs: number): Promise<RegExpMatchArray> {
        return new Promise((resolve, reject) => {
            const waiter = { pattern, resolve };
            this.waiters.push(waiter);
            setTimeout(() => {
                if (this.waiters.includes(waiter)) {
                    this.waiters = this.waiters.filter((w) => w !== waiter);
                    reject(new Error('timeout'));
                }
            }, timeoutMs);
        });
    }

    get isOpen(): boolean {
        return !this.closed;
    }

    async send(line: string): Promise<void> {
        const writer = this.port.writable?.getWriter();
        if (!writer) {
            throw new Error('The board is not connected.');
        }
        // The board's USB console drops bytes when a long line arrives at
        // once, so it goes in small pieces.
        const bytes = new TextEncoder().encode(line + '\r\n');
        try {
            for (let i = 0; i < bytes.length; i += 16) {
                await writer.write(bytes.subarray(i, i + 16));
                await sleep(30);
            }
        } finally {
            writer.releaseLock();
        }
        await sleep(300);
    }

    async close(): Promise<void> {
        this.closed = true;
        await this.reader?.cancel().catch(() => {});
        this.reader?.releaseLock();
        await this.port.close().catch(() => {});
    }
}

// Quotes a shell argument that has spaces. Both the Zephyr shell and the
// SDK's own parser read double quotes.
export function shellArg(value: string): string {
    return /[\s"]/.test(value) ? `"${value.replace(/["\\]/g, '\\$&')}"` : value;
}

export const claimCodePattern = /Claim this board with code ([A-Z]{4}-[A-Z]{4})/;
export const claimedPattern = /Claimed as device (\d+)/;

function sleep(ms: number): Promise<void> {
    return new Promise((resolve) => setTimeout(resolve, ms));
}
