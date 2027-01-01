// Run only on a local benchmark host. Arguments are the two binary directories and an H.264 MP4.
const { spawn, execFileSync } = require('node:child_process');
const { randomBytes } = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');
const { setTimeout: wait } = require('node:timers/promises');

const [baseline, candidate, source] = process.argv.slice(2).map(s => path.resolve(s));
if (!source) throw Error('usage: node compare-streams.cjs BASE_BIN RUST_BIN VIDEO.mp4');
const count = 1000;
const duration = 1800;
const dir = fs.mkdtempSync(path.join(require('node:os').tmpdir(), 'stream-comparison-'));
const children = [];
console.log('Samples:', dir);

function start(name, command, args) {
    const fd = fs.openSync(path.join(dir, name + '.log'), 'wx', 0o600);
    const child = spawn(command, args, { cwd: dir, stdio: ['ignore', fd, fd] });
    fs.closeSync(fd);
    child.on('error', error => { child.failure = error; });
    children.push(child);
    return child;
}

function stop(signal) {
    for (const child of children) {
        if (child.exitCode === null && child.signalCode === null) child.kill(signal);
    }
}

function server(bin, name, port) {
    const token = randomBytes(24).toString('hex');
    const config = path.join(dir, name + '.ini');
    const settings = [
        '[general]', 'listen_ip=127.0.0.1', '[api]', 'secret=' + token,
        '[http]', 'port=' + port, 'sslport=0', 'rootPath=' + path.join(dir, 'www'),
        '[rtsp]', 'port=' + (port + 1), 'sslport=0', '[rtmp]', 'port=0', 'sslport=0',
        '[rtp_proxy]', 'port=0', '[srt]', 'port=0', '[rtc]', 'port=0', 'tcpPort=0',
        '[onvif]', 'port=0', '[shell]', 'port=0', '[hook]', 'enable=0', '[protocol]',
        'enable_rtsp=1', 'enable_rtmp=1', 'enable_hls=0', 'enable_hls_fmp4=0',
        'enable_mp4=0', 'enable_ts=0', 'enable_fmp4=0', ''
    ];
    fs.writeFileSync(config, settings.join('\n'), { flag: 'wx', mode: 0o600 });
    const child = start(name, path.join(bin, 'MediaServer'), ['-t', '4', '-l', '3', '-c', config,
        '--log-dir', path.join(dir, name + '-logs')]);
    const http = 'http://127.0.0.1:' + port;
    return { name, child, token, http, rtsp: 'rtsp://127.0.0.1:' + (port + 1) + '/live/demo' };
}

async function sample(instance) {
    const response = await fetch(instance.http + '/index/api/getMediaList', {
        method: 'POST', signal: AbortSignal.timeout(3000), redirect: 'error',
        body: new URLSearchParams({ secret: instance.token, app: 'live', stream: 'demo' })
    });
    const result = await response.json();
    if (result.code !== 0) throw Error(instance.name + ': getMediaList returned ' + result.code);
    const readers = Object.fromEntries((result.data || []).map(s => [s.schema, s.readerCount]));
    const [rss, clock] = execFileSync('ps', ['-p', String(instance.child.pid), '-o', 'rss=,time='],
        { encoding: 'utf8', timeout: 3000 }).trim().split(/\s+/);
    const cpuSeconds = clock.split(':').reduce((t, n) => t * 60 + Number(n), 0);
    if (!(Number(rss) > 0 && Number.isFinite(cpuSeconds))) throw Error('invalid ps counters');
    // HTTP-FLV subscribes to the RTMP source; a distinct RTMP listener is disabled.
    return { rtsp: readers.rtsp, flv: readers.rtmp, rssKiB: Number(rss), cpuSeconds };
}

async function compare() {
    const instances = [server(baseline, 'baseline', 34090), server(candidate, 'rust', 34100)];
    await wait(1500);
    for (const s of instances) {
        await sample(s);
        start(s.name + '-source', 'ffmpeg', ['-nostdin', '-v', 'error', '-re', '-stream_loop', '-1',
            '-i', source, '-an', '-c:v', 'copy', '-f', 'rtsp', '-rtsp_transport', 'tcp', s.rtsp]);
    }
    await wait(3000);
    for (const s of instances) {
        for (const [protocol, url] of [['rtsp', s.rtsp], ['flv', s.http + '/live/demo.live.flv']]) {
            start(s.name + '-' + protocol, path.join(baseline, 'test_bench_pull'),
                ['-i', url, '-c', String(count), '-t', '3', '-d', '6', '-l', '2']);
        }
    }
    const ramp = performance.now();
    const samples = [];
    let begin, elapsed;
    do {
        await wait(samples.length ? 5000 : 1000);
        for (const child of children) {
            if (child.failure) throw child.failure;
            if (child.exitCode !== null || child.signalCode !== null) throw Error('stream process stopped');
        }
        const [base, rust] = await Promise.all(instances.map(sample));
        const now = performance.now();
        if (![base, rust].every(s => s.rtsp === count && s.flv === count)) {
            if (samples.length || now - ramp > 70000) throw Error('reader count mismatch ' + JSON.stringify({ base, rust }));
            continue;
        }
        begin ??= now;
        elapsed = (now - begin) / 1000;
        if (samples.length && elapsed - samples.at(-1).elapsed > 10) throw Error('sampling gap exceeded 10s');
        const row = { elapsed, base, rust };
        samples.push(row);
        fs.appendFileSync(path.join(dir, 'samples.jsonl'), JSON.stringify(row) + '\n');
    } while (!samples.length || elapsed < duration);

    const summary = { elapsed, countPerProtocol: count, samples: samples.length };
    for (const key of ['base', 'rust']) {
        const cpu = samples.at(-1)[key].cpuSeconds - samples[0][key].cpuSeconds;
        if (!(cpu > 0)) throw Error('invalid CPU delta');
        summary[key] = { cpuPct: 100 * cpu / elapsed,
            avgRssKiB: samples.reduce((sum, s) => sum + s[key].rssKiB, 0) / samples.length };
    }
    for (const metric of ['cpuPct', 'avgRssKiB']) {
        const change = (summary.rust[metric] / summary.base[metric] - 1) * 100;
        summary[metric + 'ChangePct'] = change;
        if (summary.rust[metric] > summary.base[metric] * 1.05) process.exitCode = 1;
    }
    console.log(JSON.stringify(summary));
}

for (const signal of ['SIGINT', 'SIGTERM']) {
    process.once(signal, () => { stop('SIGKILL'); process.exit(2); });
}
compare().catch(error => { console.error(error.message); process.exitCode = 1; }).finally(async () => {
    stop('SIGINT');
    await wait(2000);
    stop('SIGKILL');
    for (const name of ['baseline', 'rust']) fs.rmSync(path.join(dir, name + '.ini'), { force: true });
});
