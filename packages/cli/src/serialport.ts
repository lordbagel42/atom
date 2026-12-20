import { closeSync, constants, openSync, readSync, writeSync } from 'node:fs';
import { readdir } from 'node:fs/promises';

const SERIAL_PORT_PATTERNS = [
  /^cu\.usbserial/i,
  /^cu\.usbmodem/i,
  /^cu\.SLAB_USBtoUART/i,
  /^cu\.wchusbserial/i,
  /^ttyUSB\d+$/,
  /^ttyACM\d+$/,
];

export async function listSerialPorts(): Promise<string[]> {
  try {
    const entries = await readdir('/dev');
    return entries
      .filter((name) => SERIAL_PORT_PATTERNS.some((re) => re.test(name)))
      .sort()
      .map((name) => `/dev/${name}`);
  } catch {
    return [];
  }
}

/** A board's USB serial console, read line by line. */
export interface SerialLink {
  /** Calls listener with each line the board prints; returns a function that stops it. */
  onLine(listener: (line: string) => void): () => void;
  /** Sends one command line. */
  send(line: string): Promise<void>;
  close(): void;
}

const sleep = (ms: number) => new Promise((resolve) => setTimeout(resolve, ms));

// Zephyr's shell can lead a line with its prompt; neither console colors output, but strip escapes anyway.
const cleanLine = (line: string) =>
  line.replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '').replace(/^(atom> )+/, '').trimEnd();

/** Opens a serial port in raw mode with plain fs calls and stty, so it needs no native addon. */
export function openSerialPort(path: string, baud: number): SerialLink {
  let fd: number;
  try {
    fd = openSync(path, constants.O_RDWR | constants.O_NOCTTY | constants.O_NONBLOCK);
  } catch (err) {
    const code = (err as NodeJS.ErrnoException).code;
    if (code === 'EBUSY') {
      throw new Error(`${path} is in use by another program, such as a serial monitor. Close it and try again.`);
    }
    if (code === 'EACCES') {
      throw new Error(
        `You don't have permission to open ${path}.${process.platform === 'linux' ? ' Add yourself to the dialout group: sudo usermod -aG dialout $USER' : ''}`,
      );
    }
    throw new Error(`Could not open ${path}: ${(err as Error).message}`);
  }

  // stty gets the path, not our fd: Bun clears O_NONBLOCK on an fd it hands a
  // child. The settings last while our fd keeps the port open. -hupcl keeps
  // closing the port from resetting ESP32 boards through DTR.
  const stty = Bun.spawnSync(
    ['stty', process.platform === 'darwin' ? '-f' : '-F', path, String(baud), 'raw', '-echo', 'clocal', '-hupcl'],
    { stderr: 'pipe' },
  );
  if (stty.exitCode !== 0) {
    closeSync(fd);
    throw new Error(`Could not configure ${path}: ${stty.stderr.toString().trim()}`);
  }

  const listeners = new Set<(line: string) => void>();
  let closed = false;
  let pending = '';

  void (async () => {
    const buf = Buffer.alloc(4096);
    const decoder = new TextDecoder();
    while (!closed) {
      let n: number;
      try {
        n = readSync(fd, buf);
      } catch (err) {
        if ((err as NodeJS.ErrnoException).code === 'EAGAIN') {
          await sleep(15);
          continue;
        }
        break; // Unplugged.
      }
      if (n === 0) {
        await sleep(15);
        continue;
      }
      pending += decoder.decode(buf.subarray(0, n), { stream: true });
      const lines = pending.split(/\r?\n|\r/);
      pending = lines.pop() ?? '';
      for (const raw of lines) {
        const line = cleanLine(raw);
        if (line) for (const listener of listeners) listener(line);
      }
    }
  })();

  return {
    onLine(listener) {
      listeners.add(listener);
      return () => listeners.delete(listener);
    },
    async send(line) {
      // USB consoles drop bytes when a long line arrives at once, so it goes in small pieces.
      const bytes = Buffer.from(`${line}\r\n`);
      for (let at = 0; at < bytes.length; ) {
        try {
          at += writeSync(fd, bytes, at, Math.min(16, bytes.length - at));
        } catch (err) {
          if ((err as NodeJS.ErrnoException).code !== 'EAGAIN') {
            throw new Error(`The board stopped answering: ${(err as Error).message}`);
          }
        }
        await sleep(20);
      }
    },
    close() {
      if (closed) return;
      closed = true;
      closeSync(fd);
    },
  };
}

/** Resolves with the first line that matches pattern, or rejects after timeoutMs. */
export function waitForLine(link: SerialLink, pattern: RegExp, timeoutMs: number): Promise<RegExpMatchArray> {
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      stop();
      reject(new Error('timeout'));
    }, timeoutMs);
    const stop = link.onLine((line) => {
      const match = line.match(pattern);
      if (match) {
        clearTimeout(timer);
        stop();
        resolve(match);
      }
    });
  });
}
