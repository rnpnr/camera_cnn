/* See LICENSE for license details. */
function v4
hsv_to_rgb(v4 hsv)
{
	/* f(k(n))   = V - V*S*max(0, min(k, min(4 - k, 1)))
	 * k(n)      = fmod((n + H * 6), 6)
	 * (R, G, B) = (f(n = 5), f(n = 3), f(n = 1))
	 */
	alignas(16) f32 nval[4] = {5.0f, 3.0f, 1.0f, 0.0f};
	f32x4 n   = load_f32x4(nval);
	f32x4 H   = dup_f32x4(hsv.x);
	f32x4 S   = dup_f32x4(hsv.y);
	f32x4 V   = dup_f32x4(hsv.z);
	f32x4 six = dup_f32x4(6);

	f32x4 t   = add_f32x4(n, mul_f32x4(six, H));
	f32x4 rem = floor_f32x4(div_f32x4(t, six));
	f32x4 k   = sub_f32x4(t, mul_f32x4(rem, six));

	t = min_f32x4(sub_f32x4(dup_f32x4(4), k), dup_f32x4(1));
	t = max_f32x4(dup_f32x4(0), min_f32x4(k, t));
	t = mul_f32x4(t, mul_f32x4(S, V));

	v4 rgba;
	store_f32x4(rgba.E, sub_f32x4(V, t));
	rgba.a = hsv.a;
	return rgba;
}

function f32
ease_in_out_cubic(f32 t)
{
	f32 result;
	if (t < 0.5f) {
		result = 4.0f * t * t * t;
	} else {
		t      = -2.0f * t + 2.0f;
		result =  1.0f - t * t * t / 2.0f;
	}
	return result;
}

function f32
ease_in_out_quartic(f32 t)
{
	f32 result;
	if (t < 0.5f) {
		result = 8.0f * t * t * t * t;
	} else {
		t      = -2.0f * t + 2.0f;
		result =  1.0f - t * t * t * t / 2.0f;
	}
	return result;
}
