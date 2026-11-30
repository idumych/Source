/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "CubeHive.h"

#include <math.h>


static const int32 kCyborgCount = 7;
static const int32 kFogCount = 16;
static const int32 kPillarCount = 6;

// The part of the floor the cyborgs walk on, by the radius of the sides
static const float kWalkRadius = 0.6f;
// How tall a cyborg is, by the height of the cube
static const float kCyborgHeight = 0.3f;

// Far away, things take on the colour of the fog.
static const float kFogColor[3] = { 12, 46, 24 };

static const float kArmor[4] = { 70, 78, 74, 255 };
static const float kArmorLight[4] = { 120, 132, 125, 255 };
static const float kArmorDark[4] = { 36, 42, 39, 255 };
static const float kFace[4] = { 185, 195, 186, 255 };
static const float kEye[4] = { 255, 50, 35, 255 };
static const float kEyeGlow[4] = { 255, 40, 30, 110 };
static const float kEyeGlowFaded[4] = { 255, 40, 30, 0 };
static const float kBeamCore[4] = { 255, 140, 120, 235 };
static const float kBeamCoreEnd[4] = { 255, 90, 70, 60 };
static const float kBeamGlow[4] = { 255, 30, 20, 90 };
static const float kBeamGlowEnd[4] = { 255, 30, 20, 0 };
static const float kGreen[4] = { 110, 255, 140, 210 };


static inline CubeVector
normalized(const CubeVector& vector)
{
	float length = sqrtf(vector.Dot(vector));
	if (length < 0.0001f)
		return CubeVector(1, 0, 0);
	return vector * (1 / length);
}


static inline CubeVector
cross(const CubeVector& a, const CubeVector& b)
{
	return CubeVector(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z,
		a.x * b.y - a.y * b.x);
}


static inline void
with_alpha(const float* color, float alpha, float* out)
{
	out[0] = color[0];
	out[1] = color[1];
	out[2] = color[2];
	out[3] = alpha;
}


CubeHive::CubeHive()
	:
	fSeed(20261130),
	fTime(0),
	fRadius(0),
	fHeight(0),
	fPlaced(false)
{
}


float
CubeHive::_Random()
{
	fSeed = fSeed * 1664525 + 1013904223;
	return (fSeed >> 8) / 16777216.0f;
}


CubeVector
CubeHive::_RandomFloorPoint()
{
	float angle = _Random() * 2 * M_PI;
	float distance = (0.15f + 0.85f * sqrtf(_Random())) * fRadius
		* kWalkRadius;
	return CubeVector(distance * sinf(angle), -fHeight / 2,
		distance * cosf(angle));
}


/*!	Puts everything in its place for a cube of this size. Done again when it
	changes, which keeps the cyborgs where they are, by the size.
*/
void
CubeHive::_Place(float radius, float height)
{
	if (fPlaced) {
		float scale = radius / fRadius;
		float heightScale = height / fHeight;
		for (size_t i = 0; i < fCyborgs.size(); i++) {
			Cyborg& cyborg = fCyborgs[i];
			cyborg.position = CubeVector(cyborg.position.x * scale,
				-height / 2, cyborg.position.z * scale);
			cyborg.target = CubeVector(cyborg.target.x * scale, -height / 2,
				cyborg.target.z * scale);
			cyborg.size *= heightScale;
			cyborg.speed *= heightScale;
		}
		fRadius = radius;
		fHeight = height;
		return;
	}

	fRadius = radius;
	fHeight = height;

	for (int32 i = 0; i < kCyborgCount; i++) {
		Cyborg cyborg;
		cyborg.size = height * kCyborgHeight * (0.9f + _Random() * 0.2f);
		cyborg.speed = cyborg.size * (0.35f + _Random() * 0.2f);
		cyborg.position = _RandomFloorPoint();
		cyborg.target = _RandomFloorPoint();
		cyborg.heading = normalized(cyborg.target - cyborg.position);
		cyborg.stride = _Random() * 6;
		cyborg.pause = _Random() * 2;
		cyborg.scan = _Random() * 6;
		cyborg.scanSpeed = 0.6f + _Random() * 0.6f;
		fCyborgs.push_back(cyborg);
	}

	for (int32 i = 0; i < kFogCount; i++) {
		Fog fog;
		fog.angle = _Random() * 2 * M_PI;
		fog.distance = 0.15f + _Random() * 0.55f;
		fog.height = 0.04f + _Random() * _Random() * 0.45f;
		fog.size = 0.18f + _Random() * 0.18f;
		fog.drift = (0.03f + _Random() * 0.05f) * (_Random() < 0.5f ? -1 : 1);
		fog.phase = _Random() * 6;
		fFog.push_back(fog);
	}

	fPlaced = true;
}


void
CubeHive::Step(float seconds)
{
	fTime += seconds;
	if (!fPlaced)
		return;

	for (size_t i = 0; i < fCyborgs.size(); i++) {
		Cyborg& cyborg = fCyborgs[i];

		// The eye sweeps all the time, faster while it stands.
		cyborg.scan += seconds * cyborg.scanSpeed * (cyborg.pause > 0 ? 1.6f : 1);

		if (cyborg.pause > 0) {
			cyborg.pause -= seconds;
			continue;
		}

		CubeVector toTarget = cyborg.target - cyborg.position;
		toTarget.y = 0;
		if (toTarget.Dot(toTarget) < cyborg.size * cyborg.size * 0.04f) {
			// There: it stands and looks around, then walks on.
			cyborg.pause = 1 + _Random() * 2.5f;
			cyborg.target = _RandomFloorPoint();
			continue;
		}

		CubeVector wanted = normalized(toTarget);
		float turn = seconds * 2.5f;
		if (turn > 1)
			turn = 1;
		cyborg.heading = normalized(cyborg.heading
			+ (wanted - cyborg.heading) * turn);
		cyborg.heading.y = 0;

		cyborg.position = cyborg.position
			+ cyborg.heading * (cyborg.speed * seconds);
		cyborg.position.y = -fHeight / 2;
		cyborg.stride += seconds * 9 * cyborg.speed / cyborg.size;
	}

	for (size_t i = 0; i < fFog.size(); i++) {
		Fog& fog = fFog[i];
		fog.angle += fog.drift * seconds;
		fog.phase += seconds * 0.5f;
	}
}


void
CubeHive::Collect(const CubeCamera& camera, float radius, float height,
	std::vector<CubeTriangle>& triangles)
{
	if (radius <= 0 || height <= 0)
		return;
	if (!fPlaced || fabsf(radius - fRadius) > 0.5f
		|| fabsf(height - fHeight) > 0.5f) {
		_Place(radius, height);
	}

	// The floor's lit grid is under everything else.
	_AddFloor(camera, triangles);

	// The rest from the back to the front
	fItems.clear();
	for (size_t i = 0; i < fCyborgs.size(); i++) {
		CubeVector middle = fCyborgs[i].position
			+ CubeVector(0, fCyborgs[i].size / 2, 0);
		Item item = { camera.Depth(camera.ToView(middle)), 0, (int32)i };
		fItems.push_back(item);
	}
	for (size_t i = 0; i < fFog.size(); i++) {
		const Fog& fog = fFog[i];
		CubeVector point(sinf(fog.angle) * fog.distance * fRadius,
			fHeight * (fog.height - 0.5f),
			cosf(fog.angle) * fog.distance * fRadius);
		Item item = { camera.Depth(camera.ToView(point)), 1, (int32)i };
		fItems.push_back(item);
	}
	for (int32 i = 0; i < kPillarCount; i++) {
		float angle = (i + 0.5f) * 2 * M_PI / kPillarCount;
		CubeVector point(sinf(angle) * fRadius * 0.72f, 0,
			cosf(angle) * fRadius * 0.72f);
		Item item = { camera.Depth(camera.ToView(point)), 2, i };
		fItems.push_back(item);
	}
	Item core = { camera.Depth(camera.ToView(CubeVector(0, 0, 0))), 3, 0 };
	fItems.push_back(core);

	for (size_t i = 1; i < fItems.size(); i++) {
		for (size_t j = i; j > 0 && fItems[j].depth > fItems[j - 1].depth;
				j--) {
			Item swap = fItems[j];
			fItems[j] = fItems[j - 1];
			fItems[j - 1] = swap;
		}
	}

	for (size_t i = 0; i < fItems.size(); i++) {
		const Item& item = fItems[i];
		switch (item.kind) {
			case 0:
				_AddCyborg(camera, fCyborgs[item.index], triangles);
				break;
			case 1:
				_AddFog(camera, fFog[item.index], triangles);
				break;
			case 2:
				_AddPillar(camera, item.index, triangles);
				break;
			case 3:
				_AddCore(camera, triangles);
				break;
		}
	}
}


/*!	A triangle with its corners in the camera's space, and a colour with
	alpha for each, fading into the fog further away.
*/
void
CubeHive::_AddTriangle(const CubeCamera& camera, const CubeVector& a,
	const CubeVector& b, const CubeVector& c, const float* colorA,
	const float* colorB, const float* colorC,
	std::vector<CubeTriangle>& triangles)
{
	CubeTriangle triangle;
	triangle.texture = NULL;
	triangle.tintAmount = 0;

	const CubeVector* points[3] = { &a, &b, &c };
	const float* colors[3] = { colorA, colorB, colorC };
	const float near = camera.Eye().z - fRadius * 1.4f;
	float top = 1e9f, bottom = -1e9f;
	for (int32 i = 0; i < 3; i++) {
		CubeVertex& vertex = triangle.vertices[i];
		if (!camera.Project(*points[i], vertex.point))
			return;

		float t = (camera.Depth(*points[i]) - near) / (fRadius * 2.8f);
		t = (t < 0 ? 0 : (t > 1 ? 1 : t)) * 0.45f;
		vertex.red = colors[i][0] + (kFogColor[0] - colors[i][0]) * t;
		vertex.green = colors[i][1] + (kFogColor[1] - colors[i][1]) * t;
		vertex.blue = colors[i][2] + (kFogColor[2] - colors[i][2]) * t;
		vertex.alpha = colors[i][3];
		vertex.u = vertex.v = 0;
		top = fminf(top, vertex.point.y);
		bottom = fmaxf(bottom, vertex.point.y);
	}
	triangle.top = top;
	triangle.bottom = bottom;
	triangles.push_back(triangle);
}


/*!	A quadrangle a, b, c, d, with the colour going from its top edge (a, b)
	to its bottom edge (c, d).
*/
void
CubeHive::_AddQuad(const CubeCamera& camera, const CubeVector& a,
	const CubeVector& b, const CubeVector& c, const CubeVector& d,
	const float* colorTop, const float* colorBottom,
	std::vector<CubeTriangle>& triangles)
{
	_AddTriangle(camera, a, b, c, colorTop, colorTop, colorBottom, triangles);
	_AddTriangle(camera, a, c, d, colorTop, colorBottom, colorBottom,
		triangles);
}


/*!	A beam of light between two points in the camera's space, as wide as
	\a width on either side seen from the camera.
*/
void
CubeHive::_AddBeam(const CubeCamera& camera, const CubeVector& from,
	const CubeVector& to, float width, const float* colorFrom,
	const float* colorTo, std::vector<CubeTriangle>& triangles)
{
	CubeVector across = cross(to - from, CubeVector(0, 0, 1));
	float length = sqrtf(across.Dot(across));
	if (length < 0.001f)
		return;
	across = across * (width / length);

	_AddTriangle(camera, from - across, from + across, to + across, colorFrom,
		colorFrom, colorTo, triangles);
	_AddTriangle(camera, from - across, to + across, to - across, colorFrom,
		colorTo, colorTo, triangles);
}


/*!	The floor: a grid of faintly glowing lines, and pools of green light
	that wander over it.
*/
void
CubeHive::_AddFloor(const CubeCamera& camera,
	std::vector<CubeTriangle>& triangles)
{
	const float y = -fHeight / 2 + 1;
	const float extent = fRadius * 0.7f;
	const float half = fRadius * 0.004f;
	static const float kLine[4] = { 60, 190, 95, 80 };

	for (int32 k = -4; k <= 4; k++) {
		float offset = k * extent / 4;
		_AddQuad(camera,
			camera.ToView(CubeVector(offset - half, y, -extent)),
			camera.ToView(CubeVector(offset + half, y, -extent)),
			camera.ToView(CubeVector(offset + half, y, extent)),
			camera.ToView(CubeVector(offset - half, y, extent)),
			kLine, kLine, triangles);
		_AddQuad(camera,
			camera.ToView(CubeVector(-extent, y, offset - half)),
			camera.ToView(CubeVector(extent, y, offset - half)),
			camera.ToView(CubeVector(extent, y, offset + half)),
			camera.ToView(CubeVector(-extent, y, offset + half)),
			kLine, kLine, triangles);
	}

	static const float kPool[4] = { 70, 230, 110, 55 };
	static const float kPoolFaded[4] = { 70, 230, 110, 0 };
	for (int32 i = 0; i < 6; i++) {
		float angle = fTime * (0.05f + i * 0.011f) + i * 2.1f;
		float distance = fRadius * (0.2f + 0.35f
			* (0.5f + 0.5f * sinf(fTime * 0.09f + i)));
		CubeVector center(sinf(angle) * distance, y, cosf(angle) * distance);
		float r = fRadius * 0.14f;
		CubeVector middle = camera.ToView(center);
		const int32 kPoints = 8;
		for (int32 p = 0; p < kPoints; p++) {
			float a = p * 2 * M_PI / kPoints;
			float b = (p + 1) * 2 * M_PI / kPoints;
			_AddTriangle(camera, middle,
				camera.ToView(center + CubeVector(r * sinf(a), 0, r * cosf(a))),
				camera.ToView(center + CubeVector(r * sinf(b), 0, r * cosf(b))),
				kPool, kPoolFaded, kPoolFaded, triangles);
		}
	}
}


/*!	A cyborg always faces the camera, standing upright on the floor: armour,
	a pale face with one red eye, glowing green tubes on its chest and a
	claw for a right hand. The beam of its eye sweeps the room ahead of it
	and leaves a spot where it meets the floor.
*/
void
CubeHive::_AddCyborg(const CubeCamera& camera, const Cyborg& cyborg,
	std::vector<CubeTriangle>& triangles)
{
	const CubeVector feet = camera.ToView(cyborg.position);
	const CubeVector up = camera.Turn(CubeVector(0, 1, 0));
	const CubeVector right(1, 0, 0);
	const float size = cyborg.size;

	#define AT(x, y) (feet + right * ((x) * size) + up * ((y) * size))

	const float step = cyborg.pause > 0 ? 0 : sinf(cyborg.stride);
	const float leftLift = step > 0 ? step * 0.05f : 0;
	const float rightLift = step < 0 ? -step * 0.05f : 0;
	const float swing = step * 0.03f;

	// Legs and boots
	_AddQuad(camera, AT(-0.10f, 0.47f), AT(-0.02f, 0.47f),
		AT(-0.03f, 0.06f + leftLift), AT(-0.09f, 0.06f + leftLift),
		kArmor, kArmorDark, triangles);
	_AddQuad(camera, AT(0.02f, 0.47f), AT(0.10f, 0.47f),
		AT(0.09f, 0.06f + rightLift), AT(0.03f, 0.06f + rightLift),
		kArmor, kArmorDark, triangles);
	_AddQuad(camera, AT(-0.11f, 0.07f + leftLift), AT(-0.02f, 0.07f + leftLift),
		AT(-0.02f, leftLift), AT(-0.12f, leftLift), kArmorDark, kArmorDark,
		triangles);
	_AddQuad(camera, AT(0.02f, 0.07f + rightLift), AT(0.11f, 0.07f + rightLift),
		AT(0.12f, rightLift), AT(0.02f, rightLift), kArmorDark, kArmorDark,
		triangles);

	// Arms, swinging against the legs; the right one ends in a claw.
	_AddQuad(camera, AT(-0.21f, 0.82f), AT(-0.15f, 0.82f),
		AT(-0.15f - swing, 0.46f), AT(-0.21f - swing, 0.46f), kArmorLight,
		kArmor, triangles);
	_AddQuad(camera, AT(0.15f, 0.82f), AT(0.21f, 0.82f),
		AT(0.21f + swing, 0.48f), AT(0.15f + swing, 0.48f), kArmorLight,
		kArmor, triangles);
	_AddTriangle(camera, AT(0.15f + swing, 0.49f), AT(0.20f + swing, 0.49f),
		AT(0.13f + swing, 0.40f), kArmorDark, kArmorDark, kArmorDark,
		triangles);
	_AddTriangle(camera, AT(0.17f + swing, 0.49f), AT(0.22f + swing, 0.49f),
		AT(0.24f + swing, 0.40f), kArmorDark, kArmorDark, kArmorDark,
		triangles);

	// The body, wider at the shoulders, with a belt
	_AddQuad(camera, AT(-0.16f, 0.84f), AT(0.16f, 0.84f), AT(0.12f, 0.45f),
		AT(-0.12f, 0.45f), kArmorLight, kArmor, triangles);
	_AddQuad(camera, AT(-0.125f, 0.49f), AT(0.125f, 0.49f), AT(0.12f, 0.45f),
		AT(-0.12f, 0.45f), kArmorDark, kArmorDark, triangles);

	// The tubes on its chest glow, a little brighter and dimmer.
	float pulse = 0.6f + 0.4f * sinf(fTime * 3 + cyborg.stride * 0.3f);
	float tube[4];
	with_alpha(kGreen, kGreen[3] * pulse, tube);
	_AddQuad(camera, AT(-0.075f, 0.78f), AT(-0.055f, 0.78f), AT(-0.055f, 0.52f),
		AT(-0.075f, 0.52f), tube, tube, triangles);
	_AddQuad(camera, AT(0.055f, 0.78f), AT(0.075f, 0.78f), AT(0.075f, 0.52f),
		AT(0.055f, 0.52f), tube, tube, triangles);

	// Shoulders and neck
	_AddQuad(camera, AT(-0.22f, 0.87f), AT(-0.12f, 0.87f), AT(-0.13f, 0.78f),
		AT(-0.22f, 0.78f), kArmorLight, kArmorDark, triangles);
	_AddQuad(camera, AT(0.12f, 0.87f), AT(0.22f, 0.87f), AT(0.22f, 0.78f),
		AT(0.13f, 0.78f), kArmorLight, kArmorDark, triangles);
	_AddQuad(camera, AT(-0.035f, 0.88f), AT(0.035f, 0.88f), AT(0.035f, 0.83f),
		AT(-0.035f, 0.83f), kArmorDark, kArmorDark, triangles);

	// The head: a helmet, the face, an implant over one side
	const int32 kHeadPoints = 8;
	CubeVector head = AT(0, 0.94f);
	for (int32 i = 0; i < kHeadPoints; i++) {
		float a = i * 2 * M_PI / kHeadPoints;
		float b = (i + 1) * 2 * M_PI / kHeadPoints;
		_AddTriangle(camera, head, AT(0.085f * cosf(a), 0.94f + 0.09f * sinf(a)),
			AT(0.085f * cosf(b), 0.94f + 0.09f * sinf(b)), kArmor, kArmorLight,
			kArmorLight, triangles);
	}
	CubeVector face = AT(-0.01f, 0.925f);
	for (int32 i = 0; i < kHeadPoints; i++) {
		float a = i * 2 * M_PI / kHeadPoints;
		float b = (i + 1) * 2 * M_PI / kHeadPoints;
		_AddTriangle(camera, face,
			AT(-0.01f + 0.055f * cosf(a), 0.925f + 0.06f * sinf(a)),
			AT(-0.01f + 0.055f * cosf(b), 0.925f + 0.06f * sinf(b)), kFace,
			kFace, kFace, triangles);
	}
	_AddQuad(camera, AT(0.0f, 0.99f), AT(0.08f, 0.99f), AT(0.08f, 0.90f),
		AT(0.0f, 0.90f), kArmorDark, kArmorDark, triangles);

	// The eye, and its glow
	const float eyeX = 0.04f;
	const float eyeY = 0.945f;
	CubeVector eye = AT(eyeX, eyeY);
	for (int32 i = 0; i < kHeadPoints; i++) {
		float a = i * 2 * M_PI / kHeadPoints;
		float b = (i + 1) * 2 * M_PI / kHeadPoints;
		_AddTriangle(camera, eye,
			AT(eyeX + 0.06f * cosf(a), eyeY + 0.06f * sinf(a)),
			AT(eyeX + 0.06f * cosf(b), eyeY + 0.06f * sinf(b)), kEyeGlow,
			kEyeGlowFaded, kEyeGlowFaded, triangles);
		_AddTriangle(camera, eye,
			AT(eyeX + 0.02f * cosf(a), eyeY + 0.02f * sinf(a)),
			AT(eyeX + 0.02f * cosf(b), eyeY + 0.02f * sinf(b)), kEye, kEye,
			kEye, triangles);
	}
	#undef AT

	// The beam: ahead of it and down, sweeping from side to side, to where
	// it meets the floor
	float sweep = sinf(cyborg.scan) * 0.7f;
	CubeVector ahead = cyborg.heading;
	CubeVector direction(ahead.x * cosf(sweep) - ahead.z * sinf(sweep),
		-0.38f - 0.12f * sinf(cyborg.scan * 0.7f),
		ahead.x * sinf(sweep) + ahead.z * cosf(sweep));
	direction = normalized(direction);
	CubeVector eyeWorld = cyborg.position + CubeVector(0, eyeY * size, 0);
	float reach = (eyeY * size) / -direction.y;

	// It stops at the walls: where it is 0.95 of the way out from the axis
	// (solving |eye + direction * t| = limit across the floor).
	float limit = fRadius * 0.95f;
	float a = direction.x * direction.x + direction.z * direction.z;
	float b = 2 * (eyeWorld.x * direction.x + eyeWorld.z * direction.z);
	float c = eyeWorld.x * eyeWorld.x + eyeWorld.z * eyeWorld.z
		- limit * limit;
	float maxReach = reach;
	if (a > 0.0001f && b * b - 4 * a * c >= 0)
		maxReach = (-b + sqrtf(b * b - 4 * a * c)) / (2 * a);
	bool hitsFloor = reach <= maxReach;
	if (!hitsFloor)
		reach = maxReach;
	CubeVector spot = eyeWorld + direction * reach;
	CubeVector spotView = camera.ToView(spot);

	_AddBeam(camera, eye, spotView, fHeight * 0.012f, kBeamGlow, kBeamGlowEnd,
		triangles);
	_AddBeam(camera, eye, spotView, fHeight * 0.0035f, kBeamCore, kBeamCoreEnd,
		triangles);

	if (hitsFloor) {
		float r = fHeight * 0.02f;
		const int32 kSpotPoints = 8;
		for (int32 i = 0; i < kSpotPoints; i++) {
			float a = i * 2 * M_PI / kSpotPoints;
			float b = (i + 1) * 2 * M_PI / kSpotPoints;
			_AddTriangle(camera, spotView,
				camera.ToView(spot + CubeVector(r * sinf(a), 1, r * cosf(a))),
				camera.ToView(spot + CubeVector(r * sinf(b), 1, r * cosf(b))),
				kBeamCore, kEyeGlowFaded, kEyeGlowFaded, triangles);
		}
	}
}


/*!	A drifting bank of green fog, facing the camera, thickest in the middle.
*/
void
CubeHive::_AddFog(const CubeCamera& camera, const Fog& fog,
	std::vector<CubeTriangle>& triangles)
{
	CubeVector point(sinf(fog.angle) * fog.distance * fRadius,
		fHeight * (fog.height - 0.5f),
		cosf(fog.angle) * fog.distance * fRadius);
	CubeVector center = camera.ToView(point);
	float r = fog.size * fRadius * (1 + 0.15f * sinf(fog.phase));

	static const float kThick[4] = { 80, 215, 110, 75 };
	static const float kThin[4] = { 70, 205, 100, 0 };
	const int32 kPoints = 10;
	for (int32 i = 0; i < kPoints; i++) {
		float a = i * 2 * M_PI / kPoints;
		float b = (i + 1) * 2 * M_PI / kPoints;
		// Flatter than high
		CubeVector pa = center + CubeVector(r * cosf(a), r * 0.55f * sinf(a), 0);
		CubeVector pb = center + CubeVector(r * cosf(b), r * 0.55f * sinf(b), 0);
		_AddTriangle(camera, center, pa, pb, kThick, kThin, kThin, triangles);
	}
}


/*!	A dark pillar from the floor to the top, with a glowing green strip
	that brightens and dims.
*/
void
CubeHive::_AddPillar(const CubeCamera& camera, int32 index,
	std::vector<CubeTriangle>& triangles)
{
	float angle = (index + 0.5f) * 2 * M_PI / kPillarCount;
	CubeVector base(sinf(angle) * fRadius * 0.72f, -fHeight / 2,
		cosf(angle) * fRadius * 0.72f);
	CubeVector top = base + CubeVector(0, fHeight, 0);
	CubeVector bottomView = camera.ToView(base);
	CubeVector topView = camera.ToView(top);
	const CubeVector right(1, 0, 0);

	float width = fRadius * 0.035f;
	_AddQuad(camera, topView - right * width, topView + right * width,
		bottomView + right * width, bottomView - right * width, kArmor,
		kArmorDark, triangles);
	_AddQuad(camera, topView - right * width, topView - right * (width * 0.6f),
		bottomView - right * (width * 0.6f), bottomView - right * width,
		kArmorLight, kArmorLight, triangles);

	float pulse = 0.5f + 0.5f * sinf(fTime * 2 + index * 1.7f);
	float strip[4];
	with_alpha(kGreen, 120 + 110 * pulse, strip);
	float stripWidth = fRadius * 0.006f;
	_AddQuad(camera, topView - right * stripWidth, topView + right * stripWidth,
		bottomView + right * stripWidth, bottomView - right * stripWidth,
		strip, strip, triangles);
}


/*!	The hive's core in the middle of the floor: a column of green light,
	brightest at the bottom, with rings of light round it that rise.
*/
void
CubeHive::_AddCore(const CubeCamera& camera,
	std::vector<CubeTriangle>& triangles)
{
	const float floor = -fHeight / 2;
	const float topY = fHeight * 0.15f;
	CubeVector bottomView = camera.ToView(CubeVector(0, floor, 0));
	CubeVector topView = camera.ToView(CubeVector(0, topY, 0));
	const CubeVector right(1, 0, 0);
	float pulse = 0.75f + 0.25f * sinf(fTime * 2.4f);

	float glowBottom[4], glowTop[4], coreBottom[4], coreTop[4];
	with_alpha(kGreen, 120 * pulse, glowBottom);
	with_alpha(kGreen, 0, glowTop);
	with_alpha(kGreen, 230 * pulse, coreBottom);
	with_alpha(kGreen, 40, coreTop);

	float width = fRadius * 0.09f;
	_AddQuad(camera, topView - right * width, topView + right * width,
		bottomView + right * width, bottomView - right * width, glowTop,
		glowBottom, triangles);
	width = fRadius * 0.025f;
	_AddQuad(camera, topView - right * width, topView + right * width,
		bottomView + right * width, bottomView - right * width, coreTop,
		coreBottom, triangles);

	// Rings rising from the floor, fading out as they go
	const int32 kRingPoints = 16;
	for (int32 ring = 0; ring < 3; ring++) {
		float t = fmodf(fTime * 0.35f + ring / 3.0f, 1.0f);
		float y = floor + (topY - floor) * t;
		float r = fRadius * (0.1f + 0.04f * t);
		float alpha = 150 * (1 - t);
		float rim[4], inner[4];
		with_alpha(kGreen, alpha, rim);
		with_alpha(kGreen, 0, inner);
		float innerR = r * 0.8f;
		for (int32 i = 0; i < kRingPoints; i++) {
			float a = i * 2 * M_PI / kRingPoints;
			float b = (i + 1) * 2 * M_PI / kRingPoints;
			CubeVector outerA = camera.ToView(
				CubeVector(r * sinf(a), y, r * cosf(a)));
			CubeVector outerB = camera.ToView(
				CubeVector(r * sinf(b), y, r * cosf(b)));
			CubeVector innerA = camera.ToView(
				CubeVector(innerR * sinf(a), y, innerR * cosf(a)));
			CubeVector innerB = camera.ToView(
				CubeVector(innerR * sinf(b), y, innerR * cosf(b)));
			_AddTriangle(camera, innerA, outerA, outerB, inner, rim, rim,
				triangles);
			_AddTriangle(camera, innerA, outerB, innerB, inner, rim, inner,
				triangles);
		}
	}

}
