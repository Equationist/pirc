// Helper module for Test 14 (multi-module Hare compilation via -t .td + HARE_TD_*).

export type point = struct {
	x: i64,
	y: i64,
};

export let shared_bias: i64 = 10;

export fn add_points(a: point, b: point) point = {
	return point {
		x = a.x + b.x + shared_bias,
		y = a.y + b.y + shared_bias,
	};
};

export fn dot(a: point, b: point) i64 = {
	return a.x * b.x + a.y * b.y;
};
