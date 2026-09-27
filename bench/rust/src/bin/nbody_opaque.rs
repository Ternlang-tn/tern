// Same as nbody.rs, but hides the Vec from the optimizer so LLVM can't see its length is 5.
#[derive(Clone, Copy)]
struct Body { x: f64, y: f64, z: f64, vx: f64, vy: f64, vz: f64, m: f64 }

const PI: f64 = 3.141592653589793;
const SM: f64 = 4.0 * PI * PI;
const DP: f64 = 365.24;

fn advance(bs: &mut [Body], dt: f64) {
    let n = bs.len();
    for i in 0..n {
        for j in i + 1..n {
            let dx = bs[i].x - bs[j].x;
            let dy = bs[i].y - bs[j].y;
            let dz = bs[i].z - bs[j].z;
            let d2 = dx * dx + dy * dy + dz * dz;
            let mag = dt / (d2 * d2.sqrt());
            let mj = bs[j].m * mag;
            bs[i].vx -= dx * mj;
            bs[i].vy -= dy * mj;
            bs[i].vz -= dz * mj;
            let mi = bs[i].m * mag;
            bs[j].vx += dx * mi;
            bs[j].vy += dy * mi;
            bs[j].vz += dz * mi;
        }
    }
    for b in bs.iter_mut() {
        b.x += dt * b.vx;
        b.y += dt * b.vy;
        b.z += dt * b.vz;
    }
}

fn energy(bs: &[Body]) -> f64 {
    let mut e = 0.0;
    for (i, b) in bs.iter().enumerate() {
        e += 0.5 * b.m * (b.vx * b.vx + b.vy * b.vy + b.vz * b.vz);
        for c in &bs[i + 1..] {
            let (dx, dy, dz) = (b.x - c.x, b.y - c.y, b.z - c.z);
            e -= b.m * c.m / (dx * dx + dy * dy + dz * dz).sqrt();
        }
    }
    e
}

fn main() {
    let mut bs = vec![
        Body { x: 0.0, y: 0.0, z: 0.0, vx: 0.0, vy: 0.0, vz: 0.0, m: SM },
        Body { x: 4.84143144246472090, y: -1.16032004402742839, z: -0.103622044471123109, vx: 0.00166007664274403694 * DP, vy: 0.00769901118419740425 * DP, vz: -0.0000690460016972063023 * DP, m: 0.000954791938424326609 * SM },
        Body { x: 8.34336671824457987, y: 4.12479856412430479, z: -0.403523417114321381, vx: -0.00276742510726862411 * DP, vy: 0.00499852801234917238 * DP, vz: 0.0000230417297573763929 * DP, m: 0.000285885980666130812 * SM },
        Body { x: 12.8943695621391310, y: -15.1111514016986312, z: -0.223307578892655734, vx: 0.00296460137564761618 * DP, vy: 0.00237847173959480950 * DP, vz: -0.0000296589568540237556 * DP, m: 0.0000436624404335156298 * SM },
        Body { x: 15.3796971148509165, y: -25.9193146099879641, z: 0.179258772950371181, vx: 0.00268067772490389322 * DP, vy: 0.00162824170038242295 * DP, vz: -0.0000951592254519715870 * DP, m: 0.0000515138902046611451 * SM },
    ];
    let (mut px, mut py, mut pz) = (0.0, 0.0, 0.0);
    for b in &bs { px += b.vx * b.m; py += b.vy * b.m; pz += b.vz * b.m; }
    bs[0].vx = -px / SM; bs[0].vy = -py / SM; bs[0].vz = -pz / SM;
    println!("{:.9}", energy(&bs));
    let bs: &mut Vec<Body> = std::hint::black_box(&mut bs);
    for _ in 0..50_000_000 { advance(bs, 0.01); }
    println!("{:.9}", energy(bs));
}
