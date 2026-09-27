package main

import (
	"fmt"
	"math"
)

type Body struct{ x, y, z, vx, vy, vz, m float64 }

const (
	pi = 3.141592653589793
	sm = 4 * pi * pi
	dp = 365.24
)

func advance(bs []Body, dt float64) {
	n := len(bs)
	for i := 0; i < n; i++ {
		for j := i + 1; j < n; j++ {
			dx := bs[i].x - bs[j].x
			dy := bs[i].y - bs[j].y
			dz := bs[i].z - bs[j].z
			d2 := dx*dx + dy*dy + dz*dz
			mag := dt / (d2 * math.Sqrt(d2))
			mj := bs[j].m * mag
			bs[i].vx -= dx * mj
			bs[i].vy -= dy * mj
			bs[i].vz -= dz * mj
			mi := bs[i].m * mag
			bs[j].vx += dx * mi
			bs[j].vy += dy * mi
			bs[j].vz += dz * mi
		}
	}
	for i := range bs {
		bs[i].x += dt * bs[i].vx
		bs[i].y += dt * bs[i].vy
		bs[i].z += dt * bs[i].vz
	}
}

func energy(bs []Body) float64 {
	e := 0.0
	for i, b := range bs {
		e += 0.5 * b.m * (b.vx*b.vx + b.vy*b.vy + b.vz*b.vz)
		for j := i + 1; j < len(bs); j++ {
			dx, dy, dz := b.x-bs[j].x, b.y-bs[j].y, b.z-bs[j].z
			e -= b.m * bs[j].m / math.Sqrt(dx*dx+dy*dy+dz*dz)
		}
	}
	return e
}

func main() {
	bs := []Body{
		{0, 0, 0, 0, 0, 0, sm},
		{4.84143144246472090, -1.16032004402742839, -0.103622044471123109, 0.00166007664274403694 * dp, 0.00769901118419740425 * dp, -0.0000690460016972063023 * dp, 0.000954791938424326609 * sm},
		{8.34336671824457987, 4.12479856412430479, -0.403523417114321381, -0.00276742510726862411 * dp, 0.00499852801234917238 * dp, 0.0000230417297573763929 * dp, 0.000285885980666130812 * sm},
		{12.8943695621391310, -15.1111514016986312, -0.223307578892655734, 0.00296460137564761618 * dp, 0.00237847173959480950 * dp, -0.0000296589568540237556 * dp, 0.0000436624404335156298 * sm},
		{15.3796971148509165, -25.9193146099879641, 0.179258772950371181, 0.00268067772490389322 * dp, 0.00162824170038242295 * dp, -0.0000951592254519715870 * dp, 0.0000515138902046611451 * sm},
	}
	var px, py, pz float64
	for _, b := range bs {
		px += b.vx * b.m
		py += b.vy * b.m
		pz += b.vz * b.m
	}
	bs[0].vx, bs[0].vy, bs[0].vz = -px/sm, -py/sm, -pz/sm
	fmt.Printf("%.9f\n", energy(bs))
	for s := 0; s < 50000000; s++ {
		advance(bs, 0.01)
	}
	fmt.Printf("%.9f\n", energy(bs))
}
