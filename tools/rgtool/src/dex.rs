//! The Android app's only Java class, written as DEX bytecode by rgtool (no Java source, no
//! Gradle): `com.appliedflux.resetgeneration.Ime`, a final class whose methods are all `native`
//! (registered by native/android/main.c with RegisterNatives). It is what the framework calls
//! back when the soft keyboard's text changes (TextWatcher) and what runs on the UI thread
//! (Runnable): the keyboard commits whole words (suggestions, glide and voice typing, paste) only
//! into a text view with an InputConnection, and a native app cannot implement those interfaces
//! itself. `build-android` packs it as classes.dex (android:hasCode="true").
//!
//! The writer covers just this: one class, instance methods that are all public native (no code,
//! no fields, no constructor: main.c creates the object with JNI AllocObject), ASCII names.
//! Format: https://source.android.com/docs/core/runtime/dex-format (version 035, Android 8+).

use sha1::{Digest, Sha1};
use std::collections::BTreeMap;

pub const IME_CLASS: &str = "Lcom/appliedflux/resetgeneration/Ime;";

/// (name, return type, parameter types) of each native method
pub type Method<'a> = (&'a str, &'a str, &'a [&'a str]);

/// classes.dex of the Android app
pub fn ime_dex() -> Vec<u8> {
    native_class(
        IME_CLASS,
        "Ljava/lang/Object;",
        &["Ljava/lang/Runnable;", "Landroid/text/TextWatcher;"],
        &[
            ("run", "V", &[]),
            ("beforeTextChanged", "V", &["Ljava/lang/CharSequence;", "I", "I", "I"]),
            ("onTextChanged", "V", &["Ljava/lang/CharSequence;", "I", "I", "I"]),
            ("afterTextChanged", "V", &["Landroid/text/Editable;"]),
        ],
    )
}

const ACC_PUBLIC: u32 = 0x1;
const ACC_FINAL: u32 = 0x10;
const ACC_NATIVE: u32 = 0x100;
const NO_INDEX: u32 = 0xffff_ffff;

fn uleb(out: &mut Vec<u8>, mut v: u32) {
    loop {
        let b = (v & 0x7f) as u8;
        v >>= 7;
        if v == 0 {
            out.push(b);
            return;
        }
        out.push(b | 0x80);
    }
}

fn u32le(out: &mut Vec<u8>, v: u32) {
    out.extend_from_slice(&v.to_le_bytes());
}

fn align4(out: &mut Vec<u8>) {
    while !out.len().is_multiple_of(4) {
        out.push(0);
    }
}

fn shorty(t: &str) -> char {
    if t.starts_with('L') || t.starts_with('[') { 'L' } else { t.chars().next().unwrap() }
}

fn adler32(data: &[u8]) -> u32 {
    let (mut a, mut b) = (1u32, 0u32);
    for &x in data {
        a = (a + x as u32) % 65521;
        b = (b + a) % 65521;
    }
    b << 16 | a
}

/// A DEX file with one public final class `name` (a type descriptor) extending `superclass`,
/// implementing `interfaces`, with `methods` as public native instance methods.
pub fn native_class(name: &str, superclass: &str, interfaces: &[&str], methods: &[Method]) -> Vec<u8> {
    // strings, sorted (ASCII only: byte order is the UTF-16 code point order the format asks for)
    let mut strings: BTreeMap<String, u32> = BTreeMap::new();
    let mut types: BTreeMap<String, u32> = BTreeMap::new();
    for t in [name, superclass].iter().chain(interfaces) {
        types.insert(t.to_string(), 0);
    }
    for (m, ret, params) in methods {
        strings.insert(m.to_string(), 0);
        let s: String = std::iter::once(shorty(ret)).chain(params.iter().map(|p| shorty(p))).collect();
        strings.insert(s, 0);
        for t in std::iter::once(ret).chain(params.iter()) {
            types.insert(t.to_string(), 0);
        }
    }
    for t in types.keys() {
        strings.insert(t.clone(), 0);
    }
    assert!(strings.keys().all(|s| s.is_ascii() && !s.contains('\0')));
    for (i, v) in strings.values_mut().enumerate() {
        *v = i as u32;
    }
    // type ids sorted by string index = by descriptor
    for (i, (_, v)) in types.iter_mut().enumerate() {
        *v = i as u32;
    }
    let ty = |t: &str| types[t];
    // protos: (return type, parameter types) -> sorted by return type index, then parameter indices
    let mut protos: BTreeMap<(u32, Vec<u32>), (String, u32)> = BTreeMap::new();
    for (_, ret, params) in methods {
        let s: String = std::iter::once(shorty(ret)).chain(params.iter().map(|p| shorty(p))).collect();
        protos.insert((ty(ret), params.iter().map(|p| ty(p)).collect()), (s, 0));
    }
    for (i, (_, v)) in protos.iter_mut().enumerate() {
        v.1 = i as u32;
    }
    // methods sorted by (class, name, proto); all of this one class
    let mut mids: Vec<(u32, u32, u32)> = methods
        .iter()
        .map(|(m, ret, params)| (ty(name), strings[*m], protos[&(ty(ret), params.iter().map(|p| ty(p)).collect::<Vec<_>>())].1))
        .collect();
    mids.sort();
    assert!(mids.windows(2).all(|w| w[0] != w[1]), "duplicate method");

    let (ns, nt, np, nm) = (strings.len() as u32, types.len() as u32, protos.len() as u32, mids.len() as u32);
    let string_ids_off = 0x70u32;
    let type_ids_off = string_ids_off + 4 * ns;
    let proto_ids_off = type_ids_off + 4 * nt;
    let method_ids_off = proto_ids_off + 12 * np;
    let class_defs_off = method_ids_off + 8 * nm;
    let data_off = class_defs_off + 32;

    // data section: type lists, string data, class data, map
    let mut data: Vec<u8> = Vec::new();
    let mut lists: BTreeMap<Vec<u32>, u32> = BTreeMap::new();
    let iface: Vec<u32> = interfaces.iter().map(|t| ty(t)).collect();
    let mut want: Vec<Vec<u32>> = Vec::new();
    if !iface.is_empty() {
        want.push(iface.clone());
    }
    want.extend(protos.keys().map(|k| k.1.clone()).filter(|p| !p.is_empty()));
    let type_lists_off = data_off;
    let mut n_lists = 0;
    for l in want {
        if lists.contains_key(&l) {
            continue;
        }
        align4(&mut data);
        lists.insert(l.clone(), data_off + data.len() as u32);
        n_lists += 1;
        u32le(&mut data, l.len() as u32);
        for t in &l {
            data.extend_from_slice(&(*t as u16).to_le_bytes());
        }
    }
    let string_data_off = data_off + data.len() as u32;
    let mut string_offs = Vec::new();
    for s in strings.keys() {
        string_offs.push(data_off + data.len() as u32);
        uleb(&mut data, s.len() as u32);
        data.extend_from_slice(s.as_bytes());
        data.push(0);
    }
    let class_data_off = data_off + data.len() as u32;
    uleb(&mut data, 0); // static fields
    uleb(&mut data, 0); // instance fields
    uleb(&mut data, 0); // direct methods
    uleb(&mut data, nm); // virtual methods
    let mut prev = 0;
    for (i, _) in mids.iter().enumerate() {
        uleb(&mut data, i as u32 - prev);
        prev = i as u32;
        uleb(&mut data, ACC_PUBLIC | ACC_NATIVE);
        uleb(&mut data, 0); // no code
    }
    align4(&mut data);
    let map_off = data_off + data.len() as u32;
    let mut map: Vec<(u16, u32, u32)> = vec![
        (0x0000, 1, 0),
        (0x0001, ns, string_ids_off),
        (0x0002, nt, type_ids_off),
        (0x0003, np, proto_ids_off),
        (0x0005, nm, method_ids_off),
        (0x0006, 1, class_defs_off),
    ];
    if n_lists > 0 {
        map.push((0x1001, n_lists, type_lists_off));
    }
    map.push((0x2002, ns, string_data_off));
    map.push((0x2000, 1, class_data_off));
    map.push((0x1000, 1, map_off));
    u32le(&mut data, map.len() as u32);
    for (t, n, off) in &map {
        data.extend_from_slice(&t.to_le_bytes());
        data.extend_from_slice(&0u16.to_le_bytes());
        u32le(&mut data, *n);
        u32le(&mut data, *off);
    }
    let file_size = data_off + data.len() as u32;

    let mut f: Vec<u8> = Vec::with_capacity(file_size as usize);
    f.extend_from_slice(b"dex\n035\0");
    f.extend_from_slice(&[0; 24]); // checksum, signature: below
    for v in [file_size, 0x70, 0x1234_5678, 0, 0, map_off, ns, string_ids_off, nt, type_ids_off, np, proto_ids_off, 0, 0, nm, method_ids_off, 1, class_defs_off, file_size - data_off, data_off] {
        u32le(&mut f, v);
    }
    for off in string_offs {
        u32le(&mut f, off);
    }
    for t in types.keys() {
        u32le(&mut f, strings[t]);
    }
    for ((ret, params), (s, _)) in &protos {
        u32le(&mut f, strings[s]);
        u32le(&mut f, *ret);
        u32le(&mut f, if params.is_empty() { 0 } else { lists[params] });
    }
    for (c, n, p) in &mids {
        f.extend_from_slice(&(*c as u16).to_le_bytes());
        f.extend_from_slice(&(*p as u16).to_le_bytes());
        u32le(&mut f, *n);
    }
    for v in [ty(name), ACC_PUBLIC | ACC_FINAL, ty(superclass), if iface.is_empty() { 0 } else { lists[&iface] }, NO_INDEX, 0, class_data_off, 0] {
        u32le(&mut f, v);
    }
    assert_eq!(f.len() as u32, data_off);
    f.extend_from_slice(&data);
    let sig = Sha1::digest(&f[32..]);
    f[12..32].copy_from_slice(&sig);
    let sum = adler32(&f[12..]);
    f[8..12].copy_from_slice(&sum.to_le_bytes());
    f
}

#[cfg(test)]
mod tests {
    use super::*;

    fn rd(f: &[u8], off: usize) -> u32 {
        u32::from_le_bytes(f[off..off + 4].try_into().unwrap())
    }

    fn read_uleb(f: &[u8], pos: &mut usize) -> u32 {
        let (mut v, mut shift) = (0u32, 0);
        loop {
            let b = f[*pos];
            *pos += 1;
            v |= ((b & 0x7f) as u32) << shift;
            if b & 0x80 == 0 {
                return v;
            }
            shift += 7;
        }
    }

    fn string(f: &[u8], i: u32) -> String {
        let mut p = rd(f, rd(f, 0x3c) as usize + 4 * i as usize) as usize;
        let n = read_uleb(f, &mut p) as usize;
        assert_eq!(f[p + n], 0);
        String::from_utf8(f[p..p + n].to_vec()).unwrap()
    }

    fn type_name(f: &[u8], i: u32) -> String {
        string(f, rd(f, rd(f, 0x44) as usize + 4 * i as usize))
    }

    /// header fields, checksum and signature as Android checks them
    #[test]
    fn header_checksum_and_signature() {
        let f = ime_dex();
        assert_eq!(&f[..8], b"dex\n035\0");
        assert_eq!(rd(&f, 0x20) as usize, f.len());
        assert_eq!(rd(&f, 0x24), 0x70);
        assert_eq!(rd(&f, 0x28), 0x1234_5678);
        assert_eq!(f.len() % 4, 0);
        assert_eq!(rd(&f, 0x68) + rd(&f, 0x6c), f.len() as u32, "data runs to the end");
        assert_eq!(rd(&f, 8), adler32(&f[12..]));
        assert_eq!(&f[12..32], &Sha1::digest(&f[32..])[..]);
    }

    /// string, type and method ids are sorted as the format requires; the map is in offset order
    #[test]
    fn ids_sorted_and_map_ordered() {
        let f = ime_dex();
        let ns = rd(&f, 0x38);
        let s: Vec<String> = (0..ns).map(|i| string(&f, i)).collect();
        assert!(s.windows(2).all(|w| w[0] < w[1]), "{s:?}");
        let nt = rd(&f, 0x40);
        let t: Vec<u32> = (0..nt).map(|i| rd(&f, rd(&f, 0x44) as usize + 4 * i as usize)).collect();
        assert!(t.windows(2).all(|w| w[0] < w[1]));
        let (nm, mo) = (rd(&f, 0x58) as usize, rd(&f, 0x5c) as usize);
        let m: Vec<(u16, u32, u16)> = (0..nm)
            .map(|i| {
                let o = mo + 8 * i;
                (u16::from_le_bytes([f[o], f[o + 1]]), rd(&f, o + 4), u16::from_le_bytes([f[o + 2], f[o + 3]]))
            })
            .collect();
        assert!(m.windows(2).all(|w| w[0] < w[1]));
        let map = rd(&f, 0x34) as usize;
        let offs: Vec<u32> = (0..rd(&f, map) as usize).map(|i| rd(&f, map + 4 + 12 * i + 8)).collect();
        assert!(offs.windows(2).all(|w| w[0] < w[1]), "{offs:?}");
    }

    /// what main.c registers: the class, its interfaces and its native methods with their signatures
    #[test]
    fn ime_class_methods() {
        let f = ime_dex();
        let cd = rd(&f, 0x64) as usize;
        assert_eq!(rd(&f, 0x60), 1);
        assert_eq!(type_name(&f, rd(&f, cd)), IME_CLASS);
        assert_eq!(rd(&f, cd + 4), ACC_PUBLIC | ACC_FINAL);
        assert_eq!(type_name(&f, rd(&f, cd + 8)), "Ljava/lang/Object;");
        let il = rd(&f, cd + 12) as usize;
        let ifs: Vec<String> = (0..rd(&f, il) as usize).map(|i| type_name(&f, u16::from_le_bytes([f[il + 4 + 2 * i], f[il + 5 + 2 * i]]) as u32)).collect();
        assert_eq!(ifs, ["Ljava/lang/Runnable;", "Landroid/text/TextWatcher;"]);
        let mut p = rd(&f, cd + 24) as usize;
        let counts: Vec<u32> = (0..4).map(|_| read_uleb(&f, &mut p)).collect();
        assert_eq!(counts, [0, 0, 0, 4]);
        let mo = rd(&f, 0x5c) as usize;
        let po = rd(&f, 0x4c) as usize;
        let mut idx = 0;
        let mut got = Vec::new();
        for _ in 0..4 {
            idx += read_uleb(&f, &mut p) as usize;
            assert_eq!(read_uleb(&f, &mut p), ACC_PUBLIC | ACC_NATIVE);
            assert_eq!(read_uleb(&f, &mut p), 0);
            let o = mo + 8 * idx;
            let proto = u16::from_le_bytes([f[o + 2], f[o + 3]]) as usize;
            let pp = rd(&f, po + 12 * proto + 8) as usize;
            let params: String = if pp == 0 { String::new() } else { (0..rd(&f, pp) as usize).map(|i| type_name(&f, u16::from_le_bytes([f[pp + 4 + 2 * i], f[pp + 5 + 2 * i]]) as u32)).collect() };
            got.push(format!("{}({}){}", string(&f, rd(&f, o + 4)), params, type_name(&f, rd(&f, po + 12 * proto + 4))));
        }
        // the JNI signatures main.c's RegisterNatives table uses
        assert_eq!(got, [
            "afterTextChanged(Landroid/text/Editable;)V",
            "beforeTextChanged(Ljava/lang/CharSequence;III)V",
            "onTextChanged(Ljava/lang/CharSequence;III)V",
            "run()V",
        ]);
    }
}
