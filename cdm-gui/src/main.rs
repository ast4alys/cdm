#![cfg_attr(windows, windows_subsystem = "windows")]

mod config;
mod config_schema;
mod daemon;
mod ipc;
mod logging;
mod model;
mod offer;
mod platform;
mod theme;
mod ui;

fn main() {
    let arguments = std::env::args().collect::<Vec<_>>();
    if let Some(arg) = arguments.get(1) {
        match arg.as_str() {
            "--version" | "-V" | "version" => {
                platform::prepare_command_output();
                print_version();
                return;
            }
            // Used by the `cdm` launcher to reject a stale client before it
            // opens a window. Keep this cheap: it must not initialize logging
            // or the UI.
            "--ipc-version" => {
                platform::prepare_command_output();
                println!("{}", ipc::PROTOCOL_VERSION);
                return;
            }
            "--offer" => {
                let offer_id = arguments.get(2).and_then(|value| value.parse::<u32>().ok());
                if arguments.len() != 3 || offer_id.is_none_or(|id| id == 0) {
                    platform::prepare_command_output();
                    eprintln!("Usage: cdm-gui --offer <positive-offer-id>");
                    std::process::exit(1);
                }
                logging::init();
                if let Err(error) = ui::run_offer(offer_id.unwrap()) {
                    tracing::error!("could not open browser offer: {error}");
                    std::process::exit(1);
                }
                return;
            }
            "--browser-batch" => {
                use std::io::Read as _;

                let mut bytes = Vec::new();
                let batch = if arguments.len() == 2
                    && std::io::stdin()
                        .take((model::batch::MAX_BROWSER_BATCH_BYTES + 1) as u64)
                        .read_to_end(&mut bytes)
                        .is_ok()
                {
                    model::batch::BrowserBatch::parse(&bytes)
                } else {
                    None
                };
                let Some(batch) = batch else {
                    platform::prepare_command_output();
                    eprintln!("Invalid browser batch link list");
                    std::process::exit(1);
                };
                logging::init();
                ui::run(Some(batch));
                return;
            }
            _ => {}
        }
    }
    logging::init();
    ui::run(None);
}

fn print_version() {
    println!(
        "cdm-gui {} ({}, {}, {})",
        env!("CDM_VERSION"),
        env!("CDM_BUILD_COMMIT"),
        env!("CDM_BUILD_DATE"),
        env!("CDM_CHANNEL")
    );
}
