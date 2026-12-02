// Test 14: Cross-module import using upstream harec typedef (.td) files and linking .o files.
use m_helper;

export fn main() void = {
	let a = m_helper::point { x = 3, y = 4 };
	let b = m_helper::point { x = 5, y = 6 };
	let c = m_helper::add_points(a, b);
	assert(c.x == 18 && c.y == 20);
	assert(m_helper::dot(a, b) == 39);

	m_helper::shared_bias = 100;
	let d = m_helper::add_points(a, b);
	assert(d.x == 108 && d.y == 110);
};
