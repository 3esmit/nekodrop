// SPDX-License-Identifier: GPL-2.0-only
//! Exercise both desktop clients through Core's real child process and event path.
use super::*;
use nekodrop_contracts::service_protocol::sha256_file;
use nekodrop_core::persistence::AppPaths;
use std::{fs, time::Duration};
use tokio::sync::broadcast;

async fn next_event(
    events: &mut broadcast::Receiver<Value>,
    tr: &mut Transfers,
    core: &CoreRuntime,
) -> Value {
    loop {
        let frame = events.recv().await.unwrap();
        match field(&frame, "event") {
            "protocol.failed" | "protocol.stopped" => panic!("worker failed: {frame}"),
            "protocol.log" => eprintln!("{}", frame["data"]["line"]),
            "protocol.event" => {
                tr.event(core, &frame).unwrap();
                return frame["data"].clone();
            }
            _ => {}
        }
    }
}

#[tokio::test]
#[ignore = "build the nekodrop-airdrop upload_refusal_loopback example first (see verify.yml)"]
async fn upload_refusal_loopback() {
    let temp = tempfile::tempdir().unwrap();
    let root = temp.path();
    let exe = std::env::current_exe().unwrap();
    let profile = exe.parent().unwrap().parent().unwrap();
    fs::copy(
        profile.join("examples/upload_refusal_loopback.exe"),
        root.join("nekodrop-airdrop.exe"),
    )
    .unwrap();

    // Larger than the sender's socket budget so the first response arrives
    // during the upload even on a fast loopback connection.
    const SIZE: usize = 16 * 1024 * 1024;
    let source = root.join("payload.bin");
    let received = root.join("received/payload.bin");
    fs::write(&source, vec![0x5a; SIZE]).unwrap();
    let core = CoreRuntime::new(AppPaths::new(root, root), vec![]);
    let mut events = core.subscribe();
    let mut tr = Transfers::default();
    core.protocol(
        "protocol.start",
        &json!({"protocol":"airdrop","folder":root}),
    )
    .unwrap();
    core.protocol("protocol.look", &json!({"protocol":"airdrop","on":true}))
        .unwrap();

    let result = tokio::time::timeout(Duration::from_secs(60), async {
        while tr.peers.is_empty() {
            next_event(&mut events, &mut tr, &core).await;
        }
        let target = tr.peers[0].id.clone();
        assert!(target.starts_with("airdrop:"));

        for (i, status) in [413, 507, 200].into_iter().enumerate() {
            tr.send(
                &core,
                vec![source.to_string_lossy().into_owned()],
                vec![target.clone()],
            )
            .unwrap();
            assert!(tr.has_air_work() && !tr.finished());
            let id = tr.outgoing.keys().next().unwrap().clone();
            let mut accepted = false;
            let mut finishing = false;
            let terminal = loop {
                let msg = next_event(&mut events, &mut tr, &core).await;
                if msg["event"] != "send" {
                    continue;
                }
                assert_eq!(msg["id"], id);
                match field(&msg, "state") {
                    "asking" => {}
                    "sending" => {
                        accepted = true;
                        assert!(tr.radio_activity().0);
                    }
                    "finishing" => finishing = true,
                    _ => break msg,
                }
            };
            eprintln!("Loopback /Upload HTTP {status}: {terminal}");
            assert!(accepted);
            assert_eq!(finishing, status != 413);
            assert_eq!(
                terminal["phase"],
                if status == 413 { "upload" } else { "receipt" }
            );
            let submitted = terminal["submitted"].as_u64().unwrap();
            if status == 413 {
                assert!(submitted < SIZE as u64);
            } else {
                assert_eq!(submitted, SIZE as u64);
            }
            assert_eq!(terminal["confirmed"], status == 200);
            assert!(tr.finished() && !tr.has_air_work() && !tr.radio_activity().0);
            assert_eq!(tr.peers[0].id, target);
            assert!(!tr.peers[0].busy);
            let history = core.history();
            assert_eq!(history.len(), i + 1);
            if status == 200 {
                assert_eq!(terminal["state"], "sent");
                assert_eq!(tr.peers[0].state, "sent");
                assert_eq!(history[0].status, "done");
                assert_eq!(
                    sha256_file(&source).unwrap(),
                    sha256_file(&received).unwrap()
                );
            } else {
                assert_eq!(terminal["state"], "failed");
                assert_eq!(terminal["reason"], "upload_refused");
                assert_eq!(tr.peers[0].state, "failed");
                assert_eq!(history[0].status, "failed");
                assert_eq!(history[0].error, "upload_refused");
                assert!(!received.exists());
            }
        }
    })
    .await;
    core.shutdown().await;
    result.expect("AirDrop loopback timed out");
}
