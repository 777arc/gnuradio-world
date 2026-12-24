// Wav File Source and Wav File Sink: the editor-side half.
//
// Reading a WAV header is asynchronous here and a GNU Radio constructor is not,
// so the editor parses it: once when a file is picked, for the dialog, and again
// on the Run path, where the runner is handed the samples alone plus what the
// header said about them. blocks/src/wav_file_blocks.hpp is the other half.

export const WAV_SOURCE_ID = 'blocks_wavfile_source';
export const WAV_SINK_ID = 'blocks_wavfile_sink';
// Upstream calls it `file` in both blocks.
export const WAV_FILE_PARAM = 'file';
// Browser-only, from blocks/overlays/gnuradio/metadata.yml: a name plus a
// folder, the way SigMF Sink's destination is chosen. Never reaches a .grc.
export const WAV_SAVE_DTYPE = 'wav_file_save';
export const WAV_SUFFIX = '.wav';

export interface WavInfo {
  channels: number;
  sampleRate: number;
  encoding: 'pcm' | 'float';
  bits: number;
  dataOffset: number;
  /** Whole frames only. */
  dataBytes: number;
}

const PCM = 1, IEEE_FLOAT = 3, EXTENSIBLE = 0xfffe;
const UNKNOWN_SIZE = 0xffffffff;
// Every chunk costs a read, so a corrupt file must not cost thousands.
const MAX_CHUNKS = 256;

/** Walk the chunks up to `data`, reading headers only and never the samples. */
export async function parseWav(file: Blob): Promise<WavInfo | { error: string }> {
  const read = async (offset: number, length: number) =>
    new DataView(await file.slice(offset, offset + length).arrayBuffer());
  const tag = (view: DataView, offset: number) => String.fromCharCode(
    ...[0, 1, 2, 3].map(i => view.getUint8(offset + i)));

  const riff = await read(0, 12);
  const container = riff.byteLength === 12 ? tag(riff, 0) : '';
  if (!['RIFF', 'RF64', 'BW64'].includes(container) || tag(riff, 8) !== 'WAVE') {
    const other = container === 'fLaC' ? ' (it is FLAC)'
      : container === 'OggS' ? ' (it is Ogg)' : '';
    return { error: `This is not a WAV file${other}. Only WAV can be read here.` };
  }

  let format: Pick<WavInfo, 'channels' | 'sampleRate' | 'encoding' | 'bits'> | null = null;
  let longDataBytes: number | null = null;   // RF64's, out of its ds64 chunk
  let offset = 12;
  for (let chunk = 0; chunk < MAX_CHUNKS && offset + 8 <= file.size; ++chunk) {
    const head = await read(offset, 8);
    const id = tag(head, 0), size = head.getUint32(4, true), body = offset + 8;

    if (id === 'ds64') {
      const ds64 = await read(body, 16);
      if (ds64.byteLength === 16) longDataBytes = Number(ds64.getBigUint64(8, true));
    } else if (id === 'fmt ') {
      const fmt = await read(body, Math.min(size, 40));
      if (fmt.byteLength < 16) return { error: 'This WAV file has a damaged header.' };
      let code = fmt.getUint16(0, true);
      // An extensible header keeps the real code at the front of a GUID.
      if (code === EXTENSIBLE && fmt.byteLength >= 26) code = fmt.getUint16(24, true);
      const channels = fmt.getUint16(2, true), sampleRate = fmt.getUint32(4, true);
      const blockAlign = fmt.getUint16(12, true), bits = fmt.getUint16(14, true);
      if (code !== PCM && code !== IEEE_FLOAT)
        return { error: `This WAV file is compressed (format ${code}). ` +
                        `Convert it to PCM or float first.` };
      if (!(code === PCM ? [8, 16, 24, 32] : [32, 64]).includes(bits))
        return { error: `${bits}-bit samples cannot be read here.` };
      if (channels < 1 || channels > 24)
        return { error: `This WAV file has ${channels} channels; 1 to 24 can be read.` };
      if (blockAlign !== channels * bits / 8)
        return { error: 'This WAV file has a damaged header.' };
      format = { channels, sampleRate, encoding: code === PCM ? 'pcm' : 'float', bits };
    } else if (id === 'data') {
      if (!format) return { error: 'This WAV file has a damaged header.' };
      // A recorder that was streaming or was cut off leaves a size that is
      // missing or runs past the end: what is really there is the answer.
      const available = file.size - body;
      const declared = size !== UNKNOWN_SIZE ? size
        : container !== 'RIFF' && longDataBytes !== null ? longDataBytes : available;
      const frame = format.channels * format.bits / 8;
      const dataBytes = Math.floor(Math.min(declared, available) / frame) * frame;
      if (!dataBytes) return { error: 'This WAV file contains no samples.' };
      return { ...format, dataOffset: body, dataBytes };
    }
    offset = body + size + size % 2;
  }
  return { error: 'This WAV file has no samples in it.' };
}

/**
 * The filename a sink writes, from whatever its File parameter holds -- which in
 * a flowgraph from native GNU Radio is a path. Empty when there is no name.
 */
export function wavSinkFileName(value: string): string {
  const base = value.trim().replace(/^.*[\\/]/, '').replace(/\.wav$/i, '')
    .replace(/[:*?"<>|]+/g, '_').replace(/^\.+/, '').trim();
  return base ? base + WAV_SUFFIX : '';
}

/**
 * Whether a sink parameter applies as the block is set. Upstream has a Bits per
 * Sample for each output format, of which one is ever in effect, and two are for
 * formats that cannot be written here. Append is shown only to be turned off.
 */
export function wavSinkParamShown(id: string, params: Record<string, any>): boolean {
  const rf64 = params.format === 'FORMAT_RF64';
  switch (id) {
    case 'bits_per_sample1': return !rf64;
    case 'bits_per_sample4': return rf64;
    case 'bits_per_sample2': case 'bits_per_sample3': return false;
    case 'append': return String(params.append) !== 'False';
    default: return true;
  }
}
