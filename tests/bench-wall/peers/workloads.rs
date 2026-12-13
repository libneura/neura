// Safe native comparison for the computation and text fixtures in ../neura.
#![forbid(unsafe_code)]

use std::fmt::Write;
use std::hint::black_box;
use std::time::Instant;

const MASK: i64 = (1 << 30) - 1;

fn collatz(n: usize) -> String {
    let (mut best, mut longest, mut total) = (0, 0_i64, 0_i64);
    for start in 1..=n {
        let mut value = start as i64;
        let mut length = 1;
        while value != 1 {
            value = if value % 2 == 0 { value / 2 } else { 3 * value + 1 };
            length += 1;
        }
        total += length;
        if length > longest {
            best = start;
            longest = length;
        }
    }
    format!("collatz {best} {longest} {total}\n")
}

fn mandelbrot(n: usize) -> String {
    let mut inside = 0;
    let mut sum = 0_i64;
    for y in 0..n {
        let ci = 2.0 * y as f64 / n as f64 - 1.0;
        for x in 0..n {
            let cr = 2.0 * x as f64 / n as f64 - 1.5;
            let (mut zr, mut zi, mut tr, mut ti) = (0.0, 0.0, 0.0, 0.0);
            for _ in 0..50 {
                if tr + ti > 4.0 {
                    break;
                }
                zi = 2.0 * zr * zi + ci;
                zr = tr - ti + cr;
                tr = zr * zr;
                ti = zi * zi;
            }
            let bit = i64::from(tr + ti <= 4.0);
            inside += bit;
            sum = (sum * 31 + bit) & MASK;
        }
    }
    format!("mandelbrot {inside} {sum}\n")
}

fn fold(sum: i64, text: &str) -> i64 {
    text.bytes().fold(sum, |s, b| (s * 31 + i64::from(b)) & MASK)
}

fn string_building(n: usize) -> String {
    let mut text = String::with_capacity(n * 12);
    for i in 0..n {
        write!(text, "item {i};").unwrap();
    }
    format!("string-building {} {}\n", text.len(), fold(0, &text))
}

fn random(seed: &mut i64) -> i64 {
    *seed = (*seed * 1103515245 + 12345) & 2147483647;
    *seed
}

fn text_split(n: usize) -> String {
    let words = ["alpha", "beta", "gamma", "delta"];
    let (mut state, mut matches, mut bytes, mut sum) = (12345, 0, 0, 0);
    for _ in 0..n {
        let mut line = String::with_capacity(80);
        for j in 0..8 {
            let seed = random(&mut state);
            if j > 0 {
                line.push(',');
            }
            line.push_str(&"  "[..(seed % 3) as usize]);
            if seed % 4 == 0 {
                line.push_str(words[((seed >> 8) % 4) as usize]);
            } else {
                write!(line, "{}", (seed >> 8) % 200000 - 100000).unwrap();
            }
            if (seed >> 4) % 2 == 0 {
                line.push_str("  ");
            }
        }
        let mut parts = Vec::with_capacity(8);
        for part in line.split(',') {
            let trimmed = part.trim();
            matches += usize::from(trimmed == "beta");
            parts.push(trimmed);
        }
        let joined = parts.join("|");
        bytes += joined.len();
        sum = fold(sum, &joined);
    }
    format!("text-split {matches} {bytes} {sum}\n")
}

fn parse_int(line: &str, mut at: usize) -> Result<i32, (usize, &'static str)> {
    let negative = line.as_bytes().get(at) == Some(&b'-');
    at += usize::from(negative);
    let digits = &line.as_bytes()[at..];
    if digits.is_empty() {
        return Err((at, "empty number"));
    }
    if digits.len() > 9 {
        return Err((at, "too many digits"));
    }
    let mut value = 0;
    for (i, &byte) in digits.iter().enumerate() {
        if !byte.is_ascii_digit() {
            return Err((at + i, "invalid digit"));
        }
        value = value * 10 + i32::from(byte - b'0');
    }
    Ok(if negative { -value } else { value })
}

fn parse_results(n: usize) -> String {
    let keys = ["id", "size", "count", "weight"];
    let mut state = 12345;
    let mut lines = Vec::with_capacity(1000);
    for _ in 0..1000 {
        let seed = random(&mut state);
        let key = keys[(seed % 4) as usize];
        let num = (seed >> 4) % 1000000;
        lines.push(match (seed >> 24) % 10 {
            0 => format!("{key}{num}"),
            1 => format!("{key}={num}x"),
            2 => format!("{key}="),
            3 => format!("colour={num}"),
            4 => format!("{key}={num}0000000000"),
            5 => format!("{key}=-{num}"),
            _ => format!("{key}={num}"),
        });
    }
    let (mut parsed, mut missing, mut invalid, mut unknown, mut sum) = (0, 0, 0, 0, 0);
    for round in 0..n {
        for line in &lines {
            let Some(at) = line.find('=').filter(|&at| at > 0) else {
                missing += 1;
                continue;
            };
            match parse_int(line, at + 1) {
                Err((offset, _)) => {
                    invalid += 1;
                    sum = (sum * 31 + offset as i64) & MASK;
                }
                Ok(value) => {
                    let weight = match &line[..at] {
                        "id" => 1,
                        "size" => 3,
                        "count" => 5,
                        "weight" => 7,
                        _ => {
                            unknown += 1;
                            continue;
                        }
                    };
                    parsed += 1;
                    sum = (sum * 31 + i64::from(value) * weight + round as i64) & MASK;
                }
            }
        }
    }
    format!("parse-results {parsed} {missing} {invalid} {unknown} {sum}\n")
}

fn main() {
    let args: Vec<_> = std::env::args().collect();
    let run: fn(usize) -> String = match args[1].as_str() {
        "collatz" => collatz,
        "mandelbrot" => mandelbrot,
        "string-building" => string_building,
        "text-split" => text_split,
        "parse-results" => parse_results,
        _ => panic!("unknown workload"),
    };
    let n = args[2].parse().unwrap();
    if args.len() == 3 {
        print!("{}", run(n));
        return;
    }
    let warmups: usize = args[3].parse().unwrap();
    let samples: usize = args[4].parse().unwrap();
    assert!(n > 0 && warmups > 0 && samples > 0);
    let mut expected = String::new();
    for i in 0..warmups + samples {
        let start = Instant::now();
        let result = run(black_box(n));
        let elapsed = start.elapsed();
        if i == 0 {
            expected = result;
        } else {
            assert_eq!(result, expected);
        }
        if i >= warmups {
            eprintln!("sample {}", elapsed.as_secs_f64());
        }
    }
    print!("{expected}");
}
