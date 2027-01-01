use super::*;
use crate::nand::signature::tests::{certificate, sign};
use crate::sha256;
use std::io::{BufRead, BufReader};
use std::net::TcpListener;
use std::os::unix::fs::symlink;
use std::sync::{Arc, Mutex};

const ID: u64 = 0x0005_000E_1234_5600;
const COMMON: [u8; 16] = [0xC0; 16];
const TITLE_KEY: [u8; 16] = [0x7E; 16];

type Files = BTreeMap<String, Vec<u8>>;

/// Serves files from memory until the test ends.
fn serve(files: Files) -> (String, Arc<Mutex<Files>>, Arc<Mutex<Vec<String>>>) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let url = format!("http://{}/ccs", listener.local_addr().unwrap());
    let files = Arc::new(Mutex::new(files));
    let requests = Arc::new(Mutex::new(Vec::new()));
    let (served, seen) = (files.clone(), requests.clone());
    std::thread::spawn(move || {
        for stream in listener.incoming() {
            let mut stream = stream.unwrap();
            let mut lines = BufReader::new(stream.try_clone().unwrap()).lines();
            let request = lines.next().unwrap().unwrap();
            while !lines.next().unwrap().unwrap().is_empty() {}
            let path = request.split(' ').nth(1).unwrap();
            let name = path.strip_prefix("/ccs/").unwrap().to_owned();
            let answer = match served.lock().unwrap().get(&name) {
                Some(data) => {
                    let head = format!("HTTP/1.1 200 OK\r\ncontent-length: {}\r\n\r\n", data.len());
                    [head.as_bytes(), data].concat()
                }
                None => b"HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\n\r\nno".to_vec(),
            };
            seen.lock().unwrap().push(name);
            // A client that has seen enough can hang up.
            let _ = stream.write_all(&answer);
        }
    });
    (url, files, requests)
}

fn source(url: &str) -> Source {
    let certificate = certificate("CP");
    Source {
        server: Server::new(url).unwrap(),
        signer: sha256::digest(&certificate[0x1C8..0x2CC]),
        common: COMMON,
        meter: None,
    }
}

/// Encrypts a content without hashes and gives its hash.
fn simple(index: u16, plain: &[u8]) -> (Vec<u8>, [u8; 20]) {
    let mut data = plain.to_vec();
    data.resize(plain.len().next_multiple_of(16), 0);
    let mut iv = [0; 16];
    iv[..2].copy_from_slice(&index.to_be_bytes());
    aes::tests::encrypt(&TITLE_KEY, &mut data, iv);
    (data, sha1::digest(plain))
}

/// Encrypts a content with hashes in each block, and gives the top hashes.
fn hashed(plain: &[u8]) -> (Vec<u8>, Vec<u8>) {
    let mut padded = plain.to_vec();
    padded.resize(plain.len().next_multiple_of(0xFC00), 0);
    let above = |hashes: &[[u8; 20]]| -> Vec<Vec<u8>> {
        let table = |part: &[[u8; 20]]| {
            let mut table = part.concat();
            table.resize(320, 0);
            table
        };
        hashes.chunks(16).map(table).collect()
    };
    let digests = |tables: &[Vec<u8>]| tables.iter().map(|t| sha1::digest(t)).collect::<Vec<_>>();
    let blocks: Vec<[u8; 20]> = padded.chunks(0xFC00).map(sha1::digest).collect();
    let first = above(&blocks);
    let second = above(&digests(&first));
    let third = above(&digests(&second));
    let mut data = Vec::new();
    for (n, block) in padded.chunks(0xFC00).enumerate() {
        let mut hashes = [&first[n / 16][..], &second[n / 256], &third[n / 4096]].concat();
        hashes.resize(0x400, 0);
        aes::tests::encrypt(&TITLE_KEY, &mut hashes, [0; 16]);
        let mut block = block.to_vec();
        aes::tests::encrypt(&TITLE_KEY, &mut block, blocks[n][..16].try_into().unwrap());
        data.extend(hashes);
        data.extend(block);
    }
    (data, digests(&third).concat())
}

/// Kind, name, offset or parent, size or end, flags, content.
type Row<'a> = (u8, &'a str, u32, u32, u16, u16);

fn fst(rows: &[Row<'_>]) -> Vec<u8> {
    let mut data = b"FST\0".to_vec();
    data.extend(0x20u32.to_be_bytes());
    data.extend(1u32.to_be_bytes());
    data.resize(0x40, 0);
    let mut names = vec![0];
    let root = (1, "", 0, rows.len() as u32 + 1, 0, 0);
    for (kind, name, offset, size, flags, content) in [&[root], rows].concat() {
        let at = if name.is_empty() {
            0
        } else {
            names.len() as u32
        };
        data.extend(((u32::from(kind) << 24) | at).to_be_bytes());
        data.extend(offset.to_be_bytes());
        data.extend(size.to_be_bytes());
        data.extend(flags.to_be_bytes());
        data.extend(content.to_be_bytes());
        if !name.is_empty() {
            names.extend(name.as_bytes());
            names.push(0);
        }
    }
    data.extend(names);
    data
}

/// Metadata for contents given by kind, size and hash.
fn metadata(version: u16, contents: &[(u16, u64, [u8; 20])]) -> Vec<u8> {
    let mut records = Vec::new();
    for (index, (kind, size, hash)) in contents.iter().enumerate() {
        records.extend((0x100 + index as u32).to_be_bytes());
        records.extend((index as u16).to_be_bytes());
        records.extend(kind.to_be_bytes());
        records.extend(size.to_be_bytes());
        records.extend(hash);
        records.extend([0; 12]);
    }
    let count = (contents.len() as u16).to_be_bytes();
    let mut groups = vec![0; 0x900];
    groups[2..4].copy_from_slice(&count);
    groups[4..0x24].copy_from_slice(&sha256::digest(&records));
    let mut head = vec![0; 0x204];
    head[0x18C..0x194].copy_from_slice(&ID.to_be_bytes());
    head[0x1DC..0x1DE].copy_from_slice(&version.to_be_bytes());
    head[0x1DE..0x1E0].copy_from_slice(&count);
    head[0x1E4..].copy_from_slice(&sha256::digest(&groups));
    sign(&mut head, "CP");
    [head, groups, records, certificate("CP")].concat()
}

fn ticket() -> Vec<u8> {
    let mut ticket = vec![0; 0x350];
    ticket[0x1BC] = 1;
    ticket[0x2A8..0x2AC].copy_from_slice(&0xACu32.to_be_bytes());
    let mut key = TITLE_KEY;
    let mut iv = [0; 16];
    iv[..8].copy_from_slice(&ID.to_be_bytes());
    aes::tests::encrypt(&COMMON, &mut key, iv);
    ticket[0x1BF..0x1CF].copy_from_slice(&key);
    ticket[0x1DC..0x1E4].copy_from_slice(&ID.to_be_bytes());
    sign(&mut ticket, "XS");
    [ticket, certificate("XS")].concat()
}

struct Package {
    files: Files,
    app: Vec<u8>,
    sound: Vec<u8>,
    tail: Vec<u8>,
}

/// A title with a plain content and a hashed one, which is longer than one table of hashes covers.
fn package(version: u16) -> Package {
    let app = format!(
        "<app><title_id type=\"hexBinary\">{ID:016X}</title_id>\
         <title_version type=\"hexBinary\">{version:04X}</title_version></app>"
    )
    .into_bytes();
    let program_at = app.len().next_multiple_of(0x20);
    let mut code = app.clone();
    code.resize(program_at, 0);
    code.extend(b"a program");
    let sound: Vec<u8> = (0..17 * 0xFC00u32).map(|i| (i ^ (i >> 8)) as u8).collect();
    let tail = b"at the end".to_vec();
    let mut data = sound.clone();
    let tail_at = data.len().next_multiple_of(0x20);
    data.resize(tail_at, 0);
    data.extend(&tail);
    let list = fst(&[
        (1, "code", 0, 4, 0, 0),
        (0, "app.xml", 0, app.len() as u32, 0, 1),
        (0, "game.rpx", program_at as u32, 9, 4, 1),
        (1, "content", 0, 11, 0, 0),
        (1, "sound", 4, 8, 0, 0),
        (0, "big.bin", 0, sound.len() as u32, 0, 2),
        (0, "tail.bin", tail_at as u32, tail.len() as u32, 4, 2),
        (0x80, "in-the-game.bin", 0, 99, 0, 2),
        (1, "mount", 4, 10, 0, 0),
        (0x81, "in-the-game", 4, 11, 0, 0),
    ]);
    let (list_data, list_hash) = simple(0, &list);
    let (app_data, app_hash) = simple(1, &code);
    let (big_data, tree) = hashed(&data);
    let tmd = metadata(
        version,
        &[
            (0x2001, list.len() as u64, list_hash),
            (0x2001, code.len() as u64, app_hash),
            (0x2003, big_data.len() as u64, sha1::digest(&tree)),
            // No file is in this one, so nothing asks for it.
            (0x2001, 16, [0; 20]),
        ],
    );
    let files = [
        ("tmd", tmd),
        ("cetk", ticket()),
        ("00000100", list_data),
        ("00000101", app_data),
        ("00000102", big_data),
        ("00000102.h3", tree),
    ];
    Package {
        files: files
            .into_iter()
            .map(|(name, data)| (format!("{ID:016x}/{name}"), data))
            .collect(),
        app,
        sound,
        tail,
    }
}

fn scratch(name: &str) -> title::Staging {
    title::Staging::new(&std::env::temp_dir().join(name)).unwrap()
}

fn entries(dir: &Path) -> Vec<PathBuf> {
    title::list(dir).unwrap()
}

#[test]
fn a_title_is_downloaded_decrypted_and_later_updated() {
    let scratch = scratch("nus");
    let directory = scratch.path.join("titles/0005000e/12345600");
    let work = scratch.path.join("titles");
    fs::create_dir(&work).unwrap();
    let first = package(16);
    let (url, files, requests) = serve(first.files);
    let source = source(&url);
    assert_eq!(
        source.title(ID, &directory, &work),
        Ok(Outcome::Downloaded(16))
    );
    let read = |name: &str| fs::read(directory.join(name)).unwrap();
    assert_eq!(read("code/app.xml"), first.app);
    assert_eq!(read("content/sound/big.bin"), first.sound);
    assert_eq!(read("content/sound/tail.bin"), first.tail);
    assert!(!directory.join("content/in-the-game.bin").exists());
    assert!(directory.join("content/mount").is_dir());
    assert!(directory.join("content/in-the-game").is_dir());
    assert!(directory.join("code/title.tmd").is_file());
    assert_eq!(entries(&work), [work.join("0005000e")]);
    assert_eq!(entries(&directory).len(), 3);

    // Nothing but the list of files is needed to see that it is current.
    requests.lock().unwrap().clear();
    assert_eq!(
        source.title(ID, &directory, &work),
        Ok(Outcome::Current(16))
    );
    let list = ["tmd", "cetk", "00000100"].map(|name| format!("{ID:016x}/{name}"));
    assert_eq!(*requests.lock().unwrap(), list);

    // A lost file and a new version both replace the title.
    fs::remove_file(directory.join("content/sound/tail.bin")).unwrap();
    assert_eq!(
        source.title(ID, &directory, &work),
        Ok(Outcome::Downloaded(16))
    );
    assert_eq!(read("content/sound/tail.bin"), first.tail);
    fs::write(directory.join("content/old.bin"), "old").unwrap();
    *files.lock().unwrap() = package(32).files;
    assert_eq!(
        source.title(ID, &directory, &work),
        Ok(Outcome::Downloaded(32))
    );
    assert!(!directory.join("content/old.bin").exists());
    // An older version is signed too, but does not come back.
    *files.lock().unwrap() = package(16).files;
    let error = source.title(ID, &directory, &work).unwrap_err();
    assert!(error.contains("older than version 32"), "{error}");
    assert_eq!(title::version_of(&directory), Some(32));
    assert_eq!(entries(&work), [work.join("0005000e")]);
}

#[test]
fn a_games_update_is_installed_with_its_ticket() {
    let game = 0x0005_0000_1234_5600;
    let scratch = scratch("nus-update");
    let root = scratch.path.join("nand");
    let write = |path: &str, data: &[u8]| {
        let path = root.join(path);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, data).unwrap();
    };
    write(
        "nand.json",
        br#"{"layout":2,"seed":{"from":"","files":{}},"migrated":{},"conflicts":{}}"#,
    );
    write("slc/rights/sys/cert.sys", &certificate("XS"));
    let good = package(16).files;
    let (url, files, requests) = serve(good.clone());
    let mut source = source(&url);
    let installed = root.join("mlc/usr/title/0005000e/12345600");
    let tickets = root.join("slc/rights/ticket");
    let failed = |reason: &str| {
        let error = update(&source, game, &root).unwrap_err();
        assert!(error.contains(reason), "{error}");
        assert!(!installed.exists() && !tickets.exists());
        // Nothing stays of the download.
        let left = entries(&root).into_iter().filter(|path| path.is_dir());
        assert!(left.eq(["mlc", "slc"].map(|name| root.join(name))));
    };
    fs::create_dir(root.join("mlc")).unwrap();
    failed("not in the console storage");
    write("mlc/usr/title/00050000/12345600/code/app.xml", b"<app/>");
    failed("not in the console storage");
    write("mlc/usr/title/00050000/12345600/code/game.rpx", b"rpx");
    // While the game runs, nothing is downloaded.
    requests.lock().unwrap().clear();
    let lock = nand::lock(&root).unwrap();
    failed("in use");
    assert!(requests.lock().unwrap().is_empty());
    drop(lock);
    // The server's ticket is checked, since the network can change the parts that the download does not need.
    files
        .lock()
        .unwrap()
        .get_mut(&format!("{ID:016x}/cetk"))
        .unwrap()[0x1D8] = 0x41;
    failed("Nintendo's signature");
    files.lock().unwrap().clear();
    failed("no update for this game");
    assert!(source.newest(ID).unwrap().is_none());

    *files.lock().unwrap() = good;
    requests.lock().unwrap().clear();
    source.meter = Some(Meter::default());
    let first = update(&source, game, &root).unwrap();
    let meter = source.meter.take().unwrap();
    assert!(meter.total.get() > 0 && meter.before == meter.total);
    assert_eq!(
        (first.id, first.game, first.action),
        (ID, Some(game), nand::InstallAction::Installed)
    );
    assert_eq!(title::version_of(&installed), Some(16));
    let file = crate::nand::files_under(&tickets).unwrap();
    assert_eq!(fs::read(&file[0]).unwrap(), ticket()[..0x350]);
    // One answer gives the version, so that the server cannot send an older one after it.
    let mut asked = std::mem::take(&mut *requests.lock().unwrap());
    let all = asked.len();
    asked.sort();
    asked.dedup();
    assert_eq!((asked.len(), all), (6, 6));
    // The same version is not downloaded again.
    requests.lock().unwrap().clear();
    let again = update(&source, game, &root).unwrap();
    assert_eq!(again.action, nand::InstallAction::Unchanged);
    assert_eq!(*requests.lock().unwrap(), [format!("{ID:016x}/tmd")]);
    // A newer one replaces it, and an older one does not come back.
    *files.lock().unwrap() = package(32).files;
    let (_, metadata) = source.newest(ID).unwrap().unwrap();
    let sizes = files.lock().unwrap();
    let contents =
        ["00000100", "00000101", "00000102"].map(|name| sizes[&format!("{ID:016x}/{name}")].len());
    drop(sizes);
    assert_eq!(metadata.size(), contents.iter().sum::<usize>() as u64 + 16);
    let newer = update(&source, game, &root).unwrap();
    assert_eq!(newer.action, nand::InstallAction::Replaced);
    *files.lock().unwrap() = package(16).files;
    update(&source, game, &root).unwrap();
    assert_eq!(title::version_of(&installed), Some(32));
    // The update's own program does not stand in for the game's.
    let program = root.join("mlc/usr/title/00050000/12345600/code/game.rpx");
    fs::remove_file(&program).unwrap();
    let error = update(&source, game, &root).unwrap_err();
    assert!(error.contains("not in the console storage"), "{error}");
    assert_eq!(crate::nand::files_under(&tickets).unwrap(), file);
}

#[test]
fn a_changed_download_leaves_the_title_as_it_was() {
    let scratch = scratch("nus-changed");
    let directory = scratch.path.join("title");
    fs::create_dir(&directory).unwrap();
    fs::write(directory.join("file"), "old").unwrap();
    let good = package(16).files;
    let (url, files, _) = serve(good.clone());
    let source = source(&url);
    let name = |file: &str| format!("{ID:016x}/{file}");
    let changes: [(&str, usize, &str); 8] = [
        ("tmd", 0x1DD, "signature"),
        ("tmd", 0x210, "signature"),
        ("tmd", 0xB20, "damaged"),
        ("00000100", 0x44, "damaged"),
        ("00000101", 3, "damaged"),
        ("00000102", 0x1_0010, "damaged"),
        ("00000102", 0x10_FFFF, "damaged"),
        ("00000102.h3", 0, "damaged"),
    ];
    for (file, at, reason) in changes {
        let mut changed = good.clone();
        changed.get_mut(&name(file)).unwrap()[at] ^= 1;
        *files.lock().unwrap() = changed;
        let error = source.title(ID, &directory, &scratch.path).unwrap_err();
        assert!(error.contains(reason), "{file} {at:#x}: {error}");
    }
    for (file, reason) in [
        ("tmd", "not on Nintendo's server"),
        ("cetk", "Dump your own copy"),
        ("00000101", "not on the server"),
        ("00000102.h3", "not on the server"),
    ] {
        let mut changed = good.clone();
        changed.remove(&name(file));
        *files.lock().unwrap() = changed;
        let error = source.title(ID, &directory, &scratch.path).unwrap_err();
        assert!(error.contains(reason), "{file}: {error}");
    }
    *files.lock().unwrap() = good;
    let other = Source {
        common: [1; 16],
        server: Server::new(&url).unwrap(),
        ..source
    };
    let error = other.title(ID, &directory, &scratch.path).unwrap_err();
    assert!(error.contains("the keys are not"), "{error}");
    let key = package::title_key(&ticket(), ID, &other.common).unwrap();
    let tmd = files.lock().unwrap()[&name("tmd")].clone();
    let metadata = Metadata::parse(&tmd, ID, &other.signer).unwrap();
    let list = |source: &Source, id| {
        let to = &mut io::Cursor::new(Vec::new());
        source.content(id, &key, metadata.content(0).unwrap(), to)
    };
    // Wrong keys are told from a server that does not answer well.
    assert!(list(&other, ID).unwrap_err().damaged);
    assert!(!list(&other, ID + 1).unwrap_err().damaged);
    let stranger = Source {
        signer: SIGNER,
        common: COMMON,
        ..other
    };
    let error = stranger.title(ID, &directory, &scratch.path).unwrap_err();
    assert!(error.contains("signature"), "{error}");
    assert_eq!(fs::read_to_string(directory.join("file")).unwrap(), "old");
    assert_eq!(entries(&scratch.path), [directory]);
}

#[test]
fn a_list_of_files_cannot_name_a_place_outside_the_title() {
    let file = |name: &str| package::listing(&fst(&[(0, name, 0, 1, 0, 0)]));
    assert_eq!(file("a.bin").unwrap().files[0].path, Path::new("a.bin"));
    for name in ["..", ".", "/etc", "a/b", "a/", "../a", ""] {
        assert!(file(name).is_err(), "{name:?}");
    }
    // A directory ends after itself and within its parent.
    for (outer, inner) in [(3, 4), (3, 2), (1, 3), (9, 3)] {
        let rows = [
            (1, "a", 0, outer, 0, 0),
            (1, "b", 1, inner, 0, 0),
            (0, "c", 0, 1, 0, 0),
        ];
        assert!(package::listing(&fst(&rows)).is_err(), "{outer} {inner}");
    }
    let list = fst(&[(0, "a.bin", 0, 1, 0, 0)]);
    for length in 0..list.len() - 6 {
        assert!(package::listing(&list[..length]).is_err(), "{length}");
    }
}

/// A firmware image with an ELF file of one segment, and its body.
fn firmware(key: &[u8; 16]) -> (Vec<u8>, Vec<u8>) {
    let mut elf = vec![0; 0x54];
    elf[..6].copy_from_slice(b"\x7fELF\x01\x02");
    elf[0x1C..0x20].copy_from_slice(&0x34u32.to_be_bytes());
    elf[0x2A..0x2C].copy_from_slice(&0x20u16.to_be_bytes());
    elf[0x2C..0x2E].copy_from_slice(&1u16.to_be_bytes());
    elf[0x38..0x3C].copy_from_slice(&0x54u32.to_be_bytes());
    elf[0x44..0x48].copy_from_slice(&0x30u32.to_be_bytes());
    elf.extend([0xAB; 0x30]);
    let mut body: Vec<u8> = [0x100, 0x504, elf.len() as u32, 0]
        .iter()
        .flat_map(|word: &u32| word.to_be_bytes())
        .collect();
    body.resize(0x604, 0x11);
    body.extend(elf);
    body.resize(body.len().next_multiple_of(0x200), 0);
    let mut encrypted = body.clone();
    aes::tests::encrypt(key, &mut encrypted, [0x5A; 16]);
    (image(&encrypted, 0), body)
}

fn image(body: &[u8], flags: u8) -> Vec<u8> {
    let mut image = vec![0; 0x200];
    image[..4].copy_from_slice(b"\xEF\xA2\x82\xD9");
    image[0x1A1] = flags;
    image[0x1AC..0x1B0].copy_from_slice(&(body.len() as u32).to_be_bytes());
    image[0x1B0..0x1C4].copy_from_slice(&sha1::digest(body));
    image.extend(body);
    image
}

#[test]
fn the_firmware_body_is_decrypted_without_its_initialization_vector() {
    let key = [0x42; 16];
    let (encrypted, body) = firmware(&key);
    assert_eq!(firmware_body(&encrypted, &key).as_ref(), Ok(&body));
    assert_eq!(firmware_body(&image(&body, 1), &key).as_ref(), Ok(&body));
    assert!(
        firmware_body(&encrypted, &[1; 16])
            .unwrap_err()
            .contains("key")
    );
    let mut damaged = encrypted.clone();
    damaged[0x900] ^= 1;
    assert!(
        firmware_body(&damaged, &key)
            .unwrap_err()
            .contains("damaged")
    );
    let cut = &encrypted[..encrypted.len() - 1];
    assert!(firmware_body(cut, &key).unwrap_err().contains("cut off"));
    assert!(
        firmware_body(&body, &key)
            .unwrap_err()
            .contains("no fw.img")
    );
}

#[test]
fn another_firmware_body_is_not_replaced() {
    let scratch = scratch("nus-firmware");
    let keys = Keys {
        common: COMMON,
        firmware: [0x42; 16],
    };
    let (image, body) = firmware(&keys.firmware);
    let code = scratch.path.join("system/title/00050010/1000400a/code");
    fs::create_dir_all(&code).unwrap();
    fs::write(code.join("fw.img"), image).unwrap();
    let to = scratch.path.join("fw/fw-body.bin");
    write_firmware(&scratch.path, &keys, &to).unwrap();
    assert_eq!(fs::read(&to).unwrap(), body);
    write_firmware(&scratch.path, &keys, &to).unwrap();
    fs::write(&to, "mine").unwrap();
    let error = write_firmware(&scratch.path, &keys, &to).unwrap_err();
    assert!(error.contains("--fw"), "{error}");
    assert_eq!(fs::read_to_string(&to).unwrap(), "mine");
}

#[test]
fn settings_are_copied_from_another_dump() {
    let scratch = scratch("nus-settings");
    let (from, to) = (scratch.path.join("from"), scratch.path.join("to"));
    let write = |dump: &Path, name: &str, text: &str| {
        let path = dump.join("system").join(name);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, text).unwrap();
    };
    let otp = scratch.path.join("otp.bin");
    fs::write(&otp, [7; 1024]).unwrap();
    let copy_settings = |from: &Path, to: &Path| super::copy_settings(from, to, &otp, '1');
    write(&from, "config/system.xml", "new");
    // Nothing is taken from a dump that lacks a needed part.
    let error = copy_settings(&from, &to).unwrap_err();
    assert!(error.contains("rights"), "{error}");
    assert!(!to.join("system").exists());
    write(&from, "rights/ticket/apps/1.tik", "ticket");
    write(&to, "config/old.xml", "old");
    write(&to, "proc/prefs/cafe.xml", "old");
    write(&to, "title/file", "kept");
    copy_settings(&from, &to).unwrap();
    let read = |name: &str| fs::read_to_string(to.join("system").join(name)).ok();
    assert_eq!(read("config/system.xml").as_deref(), Some("new"));
    assert_eq!(read("rights/ticket/apps/1.tik").as_deref(), Some("ticket"));
    assert_eq!(read("title/file").as_deref(), Some("kept"));
    assert_eq!(
        (read("config/old.xml"), read("proc/prefs/cafe.xml")),
        (None, None)
    );
    // The same dump is left as it is.
    copy_settings(&from, &from).unwrap();
    assert_eq!(entries(&from.join("system")).len(), 2);
    assert_eq!(entries(&to.join("system")).len(), 4);

    // The keys are not copied, whatever their name or a link to them.
    for link in [false, true] {
        let hidden = from.join("system/config/backup");
        if link {
            symlink(&otp, &hidden).unwrap();
        } else {
            fs::copy(&otp, &hidden).unwrap();
        }
        let error = copy_settings(&from, &to).unwrap_err();
        assert!(error.contains("console's keys"), "{error}");
        // Nor are they left where the storage is created from.
        let error = copy_settings(&from, &from).unwrap_err();
        assert!(error.contains("console's keys"), "{error}");
        fs::remove_file(&hidden).unwrap();
    }
    // Keys in a folder that is replaced would be deleted.
    let prefs = to.join("system/proc/prefs/otp.bin");
    write(&to, "proc/prefs/x", "");
    fs::copy(&otp, &prefs).unwrap();
    let error = super::copy_settings(&from, &to, &prefs, '1').unwrap_err();
    assert!(error.contains("console's keys"), "{error}");
    assert!(prefs.exists());
    fs::remove_file(&prefs).unwrap();
    // The console storage is created from all of the dump.
    let backup = to.join("storage_mlc01/usr/backup");
    fs::create_dir_all(backup.parent().unwrap()).unwrap();
    fs::copy(&otp, &backup).unwrap();
    for source in [&from, &to] {
        let error = copy_settings(source, &to).unwrap_err();
        assert!(error.contains("console's keys"), "{error}");
    }
    fs::remove_file(&backup).unwrap();
    // Replacing a folder that holds the source would delete it, also through links.
    let inner = to.join("system/config/mine");
    write(&inner, "config/system.xml", "inner");
    write(&inner, "rights/ticket/apps/1.tik", "inner");
    let outer = scratch.path.join("outer");
    write(&outer, "rights/ticket/apps/1.tik", "outer");
    symlink(inner.join("system/config"), outer.join("system/config")).unwrap();
    for source in [&inner, &outer] {
        let error = copy_settings(source, &to).unwrap_err();
        assert!(error.contains("inside"), "{error}");
    }
    assert!(copy_settings(&to, &to.join("deeper/one")).is_err());
    assert!(!to.join("deeper").exists());
    let around = scratch.path.join("new/../from/deeper");
    let error = copy_settings(&from, &around).unwrap_err();
    assert!(error.contains("without .."), "{error}");
    assert!(!scratch.path.join("new").exists() && !from.join("deeper").exists());
    // Nor is anything written to where a link in the dump leads.
    let linked = scratch.path.join("linked");
    fs::create_dir_all(&linked).unwrap();
    symlink(from.join("system"), linked.join("system")).unwrap();
    write(&outer, "proc/x", "");
    fs::remove_file(outer.join("system/config")).unwrap();
    write(&outer, "config/system.xml", "outer");
    assert!(copy_settings(&outer, &linked).is_err());
    fs::remove_file(linked.join("system")).unwrap();
    symlink(&from, linked.join("storage_mlc01")).unwrap();
    let error = copy_settings(&outer, &linked).unwrap_err();
    assert!(error.contains("link"), "{error}");
    assert!(!linked.join("system").exists());
    assert!(inner.join("system/config/system.xml").exists());
    let kept = fs::read_to_string(from.join("system/config/system.xml")).unwrap();
    assert_eq!(kept, "new");
}

#[test]
fn only_downloads_that_never_match_are_blamed_on_the_keys() {
    let (url, ..) = serve(Files::from([("file".into(), b"x".to_vec())]));
    let source = source(&url);
    let run = |results: [Damage; 3]| {
        let mut results = results.into_iter();
        let ended = source.attempt("file", |_, _| Err::<(), _>(results.next().unwrap()));
        ended.unwrap_err().damaged
    };
    let lost = || Damage::Io(io::Error::other("lost"));
    assert!(run([Damage::Hash, Damage::Hash, Damage::Hash]));
    assert!(!run([lost(), lost(), Damage::Hash]));
    assert!(!run([Damage::Hash, Damage::Hash, lost()]));
}

#[test]
fn a_file_that_appears_meanwhile_is_not_renamed_over() {
    let scratch = scratch("nus-rename");
    let (from, to) = (scratch.path.join("from"), scratch.path.join("to"));
    fs::write(&from, "new").unwrap();
    fs::write(&to, "old").unwrap();
    let error = title::rename_new(&from, &to).unwrap_err();
    assert_eq!(error.kind(), io::ErrorKind::AlreadyExists);
    assert_eq!(fs::read_to_string(&to).unwrap(), "old");
    fs::remove_file(&to).unwrap();
    title::rename_new(&from, &to).unwrap();
    assert_eq!(fs::read_to_string(&to).unwrap(), "new");
}

#[test]
fn the_keys_come_from_a_whole_otp_dump() {
    let scratch = scratch("nus-otp");
    let path = scratch.path.join("otp.bin");
    let mut otp: Vec<u8> = (0..0x400u32).map(|i| ((i * 31) >> 3) as u8).collect();
    fs::write(&path, &otp).unwrap();
    let keys = Keys::read(&path).unwrap();
    assert_eq!(
        (&keys.firmware[..], &keys.common[..]),
        (&otp[0x90..0xA0], &otp[0xE0..0xF0])
    );
    let problem = |otp: &[u8]| {
        fs::write(&path, otp).unwrap();
        Keys::read(&path).err().unwrap()
    };
    assert!(problem(&otp[1..]).contains("1024 bytes"));
    assert!(problem(&[&otp[..], &[0]].concat()).contains("1024 bytes"));
    otp[0xE0..0xF0].fill(0);
    assert!(problem(&otp).contains("empty"));
}

#[test]
fn system_titles_follow_the_region() {
    let titles = |name| system_titles(region_digit(name).unwrap());
    let usa = titles("usa");
    assert_eq!((usa.len(), usa[0]), (53, OS_TITLE));
    assert!(usa.contains(&0x0005_0010_1004_0100) && usa.contains(&0x0005_0030_1001_A10A));
    let eur = titles("EUR");
    assert_eq!(eur.len(), 52);
    assert!(eur.contains(&0x0005_0010_1004_0200) && !eur.contains(&0x0005_0010_1004_0100));
    assert_eq!(region_digit("chn"), None);

    let scratch = scratch("nus-region");
    assert_eq!(region_of(&scratch.path), None);
    let menu = |low: &str| {
        let menus = scratch.path.join("storage_mlc01/sys/title/00050010");
        fs::create_dir_all(menus.join(low).join("code")).unwrap();
    };
    menu("10040200");
    assert!(check_region(&scratch.path, '2').is_ok());
    assert!(check_region(&scratch.path, '1').is_err());
    assert_eq!(region_of(&scratch.path), Some('2'));
    menu("10040100");
    assert!(check_region(&scratch.path, '1').is_ok());
    assert_eq!(region_of(&scratch.path), None);
}
