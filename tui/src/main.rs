use clap::Parser;
use sai_tui::{
    client::{self, Client, Service},
    command::{self, Command},
    rates::Rates,
    ui,
};
use serde_json::json;
use std::{
    fs::OpenOptions,
    io::{self, Write},
    net::SocketAddr,
    path::{Path, PathBuf},
    process::ExitCode,
    thread,
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};

#[derive(Parser, Debug)]
#[command(
    version,
    about = "SAI management: binary/buffered Thrift; all mutations require explicit confirmation",
    after_help = "Use --command 'help' or --command 'help KIND' for the full field schema.\nNo authentication: use an isolated lab or SSH tunnel. Endpoint must be a numeric IP:port (IPv6: [::1]:9090), avoiding unbounded DNS resolution."
)]
struct Args {
    #[arg(long, default_value = "127.0.0.1:9090")]
    endpoint: SocketAddr,
    #[arg(long,default_value_t=2000,value_parser=clap::value_parser!(u64).range(100..=60000))]
    timeout_ms: u64,
    /// Print one real discovery snapshot as JSON, then exit.
    #[arg(long, conflicts_with = "command")]
    snapshot: bool,
    /// Validated command (quote as one argument). No mutation without --yes.
    #[arg(long)]
    command: Option<String>,
    /// Explicitly approve the batch mutation. Never enables automatic retries.
    #[arg(long, requires = "command")]
    yes: bool,
    /// Number of samples for --command 'counters PORT_OID' (JSON lines).
    #[arg(long,default_value_t=1,value_parser=clap::value_parser!(u32).range(1..=10000))]
    samples: u32,
    /// UI counter polling and batch sampling interval; actual elapsed time drives rates.
    #[arg(long,default_value_t=1000,value_parser=clap::value_parser!(u64).range(100..=60000))]
    interval_ms: u64,
    /// Append each batch result (request, every RPC outcome and SAI status) as one JSON line.
    #[arg(long)]
    transcript: Option<PathBuf>,
}
fn emit(value: &serde_json::Value, pretty: bool) -> io::Result<()> {
    let mut out = io::stdout().lock();
    if pretty {
        serde_json::to_writer_pretty(&mut out, value)?;
    } else {
        serde_json::to_writer(&mut out, value)?;
    }
    writeln!(out)?;
    out.flush()
}
/// One JSON line per request, appended and flushed before the command reports
/// its result. A transcript that cannot be written fails the command.
fn transcribe(
    path: Option<&Path>,
    endpoint: SocketAddr,
    record: &serde_json::Value,
) -> io::Result<()> {
    let Some(path) = path else { return Ok(()) };
    let timestamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(io::Error::other)?
        .as_secs_f64();
    let mut line = serde_json::to_vec(
        &json!({"unix_seconds":timestamp,"endpoint":endpoint.to_string(),"record":record}),
    )?;
    line.push(b'\n');
    let mut file = OpenOptions::new().create(true).append(true).open(path)?;
    file.write_all(&line)?;
    file.sync_data()
}
fn run(args: Args) -> Result<bool, Box<dyn std::error::Error>> {
    if args.transcript.is_some() && args.command.is_none() && !args.snapshot {
        return Err(io::Error::other("--transcript applies to --command and --snapshot").into());
    }
    let transcript = args.transcript.as_deref();
    let mut client = Client {
        endpoint: args.endpoint,
        timeout: Duration::from_millis(args.timeout_ms),
    };
    let interval = Duration::from_millis(args.interval_ms);
    if let Some(text) = args.command {
        // Reject invalid/unconfirmed commands before opening a socket.
        let command = command::parse(&text).map_err(io::Error::other)?;
        let approval = command::approve(&command, args.yes).map_err(io::Error::other)?;
        if let Command::Counters { key } = &command {
            let mut rates = Rates::new(interval);
            for index in 0..args.samples {
                let start = Instant::now();
                let timestamp = SystemTime::now().duration_since(UNIX_EPOCH)?.as_secs_f64();
                match client.counters(key) {
                    Ok(counters) => {
                        let sample = rates.sample(Instant::now(), &counters);
                        let record = json!({"ok":true,"key":key,"sample":index+1,"unix_seconds":timestamp,"counters":counters,"rates":sample});
                        transcribe(transcript, args.endpoint, &record)?;
                        emit(&record, false)?;
                    }
                    Err(error) => {
                        let sample = rates.disconnected(&error.to_string());
                        let record = json!({"ok":false,"key":key,"sample":index+1,"error":error,"rates":sample});
                        transcribe(transcript, args.endpoint, &record)?;
                        emit(&record, false)?;
                        return Ok(false);
                    }
                }
                if index + 1 < args.samples {
                    thread::sleep(interval.saturating_sub(start.elapsed()));
                }
            }
            return Ok(true);
        }
        if args.samples != 1 {
            return Err(io::Error::other("--samples applies only to counters commands").into());
        }
        if command.mutates() {
            eprintln!("Explicit --yes approval: {command:?}. Sending once; failures can have partial effects.");
        }
        let result = client::execute(&mut client, &command, approval);
        let record = json!({"ok":result.ok,"command":text,"result":result.value});
        transcribe(transcript, args.endpoint, &record)?;
        emit(&record, true)?;
        return Ok(result.ok);
    }
    if args.samples != 1 {
        return Err(io::Error::other("--samples requires --command 'counters PORT_OID'").into());
    }
    if args.snapshot {
        match client.snapshot() {
            Ok(inventory) => {
                let record = json!({"ok":true,"inventory":client::inventory_json(&inventory)});
                transcribe(transcript, args.endpoint, &record)?;
                emit(&record, true)?;
                Ok(true)
            }
            Err(error) => {
                let record = json!({"ok":false,"error":error});
                transcribe(transcript, args.endpoint, &record)?;
                emit(&record, true)?;
                Ok(false)
            }
        }
    } else {
        ui::run(client, interval)?;
        Ok(true)
    }
}
fn main() -> ExitCode {
    match run(Args::parse()) {
        Ok(true) => ExitCode::SUCCESS,
        Ok(false) => ExitCode::FAILURE,
        Err(error) => {
            let _ = emit(&json!({"ok":false,"error":error.to_string()}), false);
            eprintln!("sai-tui: {error}");
            ExitCode::FAILURE
        }
    }
}
