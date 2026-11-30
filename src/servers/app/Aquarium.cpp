/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "Aquarium.h"

#include <math.h>


static const int32 kFishCount = 12;
static const int32 kBubbleCount = 18;
static const int32 kPlantCount = 10;
static const int32 kLightCount = 9;
static const int32 kPlantSegments = 8;

// The part of the cube the fish stay in: inside a cylinder, by the radius
// of the sides, and between the floor and the surface, by the height
static const float kSwimRadius = 0.6f;
static const float kSwimTop = 0.34f;
static const float kSwimBottom = -0.38f;

static const float kWater[3] = { 40, 110, 140 };


/*!	The kinds of fish: their colours (back, belly, fins), and how high their
	body is for its length.
*/
struct FishKind {
	float	back[3];
	float	belly[3];
	float	fins[3];
	float	bodyHeight;
	bool	stripes;
};

static const FishKind kFishKinds[] = {
	// yellow, with blue fins
	{ { 225, 180, 30 }, { 255, 236, 130 }, { 50, 110, 215 }, 0.30f, false },
	// orange, with white bands
	{ { 235, 100, 25 }, { 255, 175, 95 }, { 215, 80, 20 }, 0.34f, true },
	// slender and blue-green
	{ { 20, 85, 115 }, { 150, 225, 225 }, { 40, 160, 190 }, 0.19f, false },
	// round and purple
	{ { 120, 55, 165 }, { 230, 140, 200 }, { 175, 85, 205 }, 0.46f, false }
};
static const int32 kFishKindCount
	= sizeof(kFishKinds) / sizeof(kFishKinds[0]);

static const float kPlantColors[][2][3] = {
	{ { 20, 90, 35 }, { 110, 190, 80 } },
	{ { 60, 80, 20 }, { 160, 175, 60 } },
	{ { 90, 30, 30 }, { 190, 80, 60 } }
};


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
mix_color(const float* a, const float* b, float t, float* out)
{
	for (int32 i = 0; i < 3; i++)
		out[i] = a[i] + (b[i] - a[i]) * t;
}


Aquarium::Aquarium()
	:
	fSeed(20261130),
	fTime(0),
	fRadius(0),
	fHeight(0),
	fPlaced(false)
{
}


float
Aquarium::_Random()
{
	fSeed = fSeed * 1664525 + 1013904223;
	return (fSeed >> 8) / 16777216.0f;
}


CubeVector
Aquarium::_RandomPoint()
{
	float angle = _Random() * 2 * M_PI;
	float distance = sqrtf(_Random()) * fRadius * kSwimRadius;
	float y = fHeight * (kSwimBottom + _Random() * (kSwimTop - kSwimBottom));
	return CubeVector(distance * sinf(angle), y, distance * cosf(angle));
}


/*!	Puts everything in its place, for a cube of this size. Done again when
	it changes, which keeps the fish where they are, by the size.
*/
void
Aquarium::_Place(float radius, float height)
{
	if (fPlaced) {
		float scale = radius / fRadius;
		float heightScale = height / fHeight;
		for (size_t i = 0; i < fFish.size(); i++) {
			Fish& fish = fFish[i];
			fish.position.x *= scale;
			fish.position.z *= scale;
			fish.position.y *= heightScale;
			fish.target.x *= scale;
			fish.target.z *= scale;
			fish.target.y *= heightScale;
			fish.size *= heightScale;
			fish.speed *= heightScale;
		}
		fRadius = radius;
		fHeight = height;
		return;
	}

	fRadius = radius;
	fHeight = height;

	for (int32 i = 0; i < kFishCount; i++) {
		Fish fish;
		fish.kind = i % kFishKindCount;
		fish.size = height * (0.09f + _Random() * 0.05f);
		fish.speed = fish.size * (0.9f + _Random() * 0.7f);
		fish.position = _RandomPoint();
		fish.target = _RandomPoint();
		fish.heading = normalized(fish.target - fish.position);
		fish.phase = _Random() * 6;
		fish.retarget = 2 + _Random() * 6;
		fFish.push_back(fish);
	}

	for (int32 i = 0; i < kBubbleCount; i++) {
		Bubble bubble;
		// From three places on the floor
		int32 source = i % 3;
		bubble.angle = source * 2.1f + 0.6f + _Random() * 0.15f;
		bubble.distance = 0.45f + source * 0.08f;
		bubble.height = _Random();
		bubble.speed = 0.12f + _Random() * 0.1f;
		bubble.size = 0.008f + _Random() * 0.01f;
		bubble.phase = _Random() * 6;
		fBubbles.push_back(bubble);
	}

	for (int32 i = 0; i < kPlantCount; i++) {
		Plant plant;
		plant.angle = i * 2 * M_PI / kPlantCount + _Random() * 0.4f;
		plant.distance = 0.5f + _Random() * 0.3f;
		plant.height = 0.22f + _Random() * 0.22f;
		plant.phase = _Random() * 6;
		plant.color = i % 3;
		fPlants.push_back(plant);
	}

	fPlaced = true;
}


void
Aquarium::Step(float seconds)
{
	fTime += seconds;
	if (!fPlaced)
		return;

	for (size_t i = 0; i < fFish.size(); i++) {
		Fish& fish = fFish[i];

		fish.retarget -= seconds;
		CubeVector toTarget = fish.target - fish.position;
		if (fish.retarget <= 0 || toTarget.Dot(toTarget)
				< fish.size * fish.size * 4) {
			fish.target = _RandomPoint();
			fish.retarget = 4 + _Random() * 5;
		}

		// Turning towards where it swims to, gently, and mostly level
		CubeVector wanted = normalized(fish.target - fish.position);
		wanted.y *= 0.5f;
		float turn = seconds * 1.4f;
		if (turn > 1)
			turn = 1;
		fish.heading = normalized(fish.heading + (wanted - fish.heading) * turn);

		fish.position = fish.position + fish.heading * (fish.speed * seconds);
		fish.phase += seconds * (5 + 4 * fish.speed / fish.size);

		// It stays in the water.
		float distance = sqrtf(fish.position.x * fish.position.x
			+ fish.position.z * fish.position.z);
		float limit = fRadius * kSwimRadius * 1.1f;
		if (distance > limit) {
			fish.position.x *= limit / distance;
			fish.position.z *= limit / distance;
		}
		float top = fHeight * kSwimTop * 1.1f;
		float bottom = fHeight * kSwimBottom * 1.1f;
		if (fish.position.y > top)
			fish.position.y = top;
		if (fish.position.y < bottom)
			fish.position.y = bottom;
	}

	for (size_t i = 0; i < fBubbles.size(); i++) {
		Bubble& bubble = fBubbles[i];
		bubble.height += bubble.speed * seconds;
		bubble.phase += seconds * 3;
		if (bubble.height > 0.97f) {
			bubble.height = 0;
			bubble.speed = 0.12f + _Random() * 0.1f;
			bubble.size = 0.008f + _Random() * 0.01f;
		}
	}
}


void
Aquarium::Collect(const CubeCamera& camera, float radius, float height,
	int32 sides, std::vector<CubeTriangle>& triangles)
{
	if (radius <= 0 || height <= 0)
		return;
	if (!fPlaced || fabsf(radius - fRadius) > 0.5f
		|| fabsf(height - fHeight) > 0.5f) {
		_Place(radius, height);
	}

	// The light on the floor is under everything else.
	for (int32 i = 0; i < kLightCount; i++)
		_AddLight(camera, i, triangles);

	// The rest from the back to the front
	fItems.clear();
	for (size_t i = 0; i < fFish.size(); i++) {
		Item item = { camera.Depth(camera.ToView(fFish[i].position)), 0,
			(int32)i };
		fItems.push_back(item);
	}
	for (size_t i = 0; i < fBubbles.size(); i++) {
		const Bubble& bubble = fBubbles[i];
		CubeVector point(sinf(bubble.angle) * bubble.distance * fRadius,
			fHeight * (bubble.height - 0.5f),
			cosf(bubble.angle) * bubble.distance * fRadius);
		Item item = { camera.Depth(camera.ToView(point)), 1, (int32)i };
		fItems.push_back(item);
	}
	for (size_t i = 0; i < fPlants.size(); i++) {
		const Plant& plant = fPlants[i];
		CubeVector point(sinf(plant.angle) * plant.distance * fRadius,
			-fHeight / 2, cosf(plant.angle) * plant.distance * fRadius);
		Item item = { camera.Depth(camera.ToView(point)), 2, (int32)i };
		fItems.push_back(item);
	}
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
				_AddFish(camera, fFish[item.index], triangles);
				break;
			case 1:
				_AddBubble(camera, fBubbles[item.index], triangles);
				break;
			case 2:
				_AddPlant(camera, fPlants[item.index], triangles);
				break;
		}
	}
}


/*!	Further away, the water's colour takes over.
*/
void
Aquarium::_Haze(const CubeCamera& camera, const CubeVector& view,
	const float* in, float* out) const
{
	float near = camera.Eye().z - fRadius * 1.4f;
	float t = (camera.Depth(view) - near) / (fRadius * 2.8f);
	t = t < 0 ? 0 : (t > 1 ? 1 : t);
	mix_color(in, kWater, t * 0.5f, out);
	out[3] = in[3];
}


/*!	A triangle with its corners in the camera's space, and a colour with
	alpha for each.
*/
void
Aquarium::_AddTriangle(const CubeCamera& camera, const CubeVector& a,
	const CubeVector& b, const CubeVector& c, const float* colorA,
	const float* colorB, const float* colorC,
	std::vector<CubeTriangle>& triangles)
{
	CubeTriangle triangle;
	triangle.texture = NULL;
	triangle.tintAmount = 0;

	const CubeVector* points[3] = { &a, &b, &c };
	const float* colors[3] = { colorA, colorB, colorC };
	float top = 1e9f, bottom = -1e9f;
	for (int32 i = 0; i < 3; i++) {
		CubeVertex& vertex = triangle.vertices[i];
		if (!camera.Project(*points[i], vertex.point))
			return;
		float hazed[4];
		_Haze(camera, *points[i], colors[i], hazed);
		vertex.red = hazed[0];
		vertex.green = hazed[1];
		vertex.blue = hazed[2];
		vertex.alpha = hazed[3];
		vertex.u = vertex.v = 0;
		top = fminf(top, vertex.point.y);
		bottom = fmaxf(bottom, vertex.point.y);
	}
	triangle.top = top;
	triangle.bottom = bottom;
	triangles.push_back(triangle);
}


/*!	A fish is drawn as its outline from the side, standing upright along
	the way it swims: from the side it is a whole fish, from the front a
	thin one. Its tail swings from side to side, and so does the back of
	its body, a little.
*/
void
Aquarium::_AddFish(const CubeCamera& camera, const Fish& fish,
	std::vector<CubeTriangle>& triangles)
{
	const FishKind& kind = kFishKinds[fish.kind];
	const float h = kind.bodyHeight;

	CubeVector forward = normalized(fish.heading);
	CubeVector side = normalized(cross(forward, CubeVector(0, 1, 0)));
	CubeVector up = cross(side, forward);

	float swing = sinf(fish.phase) * 0.45f;
	const float tailJoint = -0.36f;

	// From the fish's own space (length 1, forward along x) to the camera's
	#define AT(x, y, z) camera.ToView(fish.position \
		+ forward * ((x) * fish.size) + up * ((y) * fish.size) \
		+ side * ((z) * fish.size))

	// The body: a fan of points round it, darker on the back
	const int32 kOutline = 14;
	CubeVector outline[kOutline];
	float outlineColor[kOutline][4];
	for (int32 i = 0; i < kOutline; i++) {
		float t = i * 2 * M_PI / kOutline;
		float x = 0.46f * cosf(t) + 0.04f;
		// Pointed towards the tail
		float y = h * sinf(t) * (x < 0 ? 1 + x * 0.9f : 1);
		float bend = x < 0 ? -x * swing * 0.35f : 0;
		outline[i] = AT(x, y, bend);
		float t2 = 0.5f + 0.5f * sinf(t);
		mix_color(kind.belly, kind.back, t2, outlineColor[i]);
		outlineColor[i][3] = 255;
	}
	CubeVector center = AT(0.02f, 0, 0);
	float centerColor[4];
	mix_color(kind.belly, kind.back, 0.45f, centerColor);
	for (int32 i = 0; i < 3; i++)
		centerColor[i] = fminf(255, centerColor[i] * 1.1f);
	centerColor[3] = 255;

	// The tail first, behind the body
	float tipX = tailJoint - 0.26f * cosf(swing);
	float tipZ = -0.26f * sinf(swing);
	float notchX = tailJoint - 0.18f * cosf(swing);
	float notchZ = -0.18f * sinf(swing);
	CubeVector joint = AT(tailJoint + 0.04f, 0, 0);
	CubeVector tailTop = AT(tipX, 0.24f, tipZ);
	CubeVector tailNotch = AT(notchX, 0, notchZ);
	CubeVector tailBottom = AT(tipX, -0.24f, tipZ);
	float fin[4] = { kind.fins[0], kind.fins[1], kind.fins[2], 235 };
	float finTip[4] = { fminf(255, kind.fins[0] * 1.3f),
		fminf(255, kind.fins[1] * 1.3f), fminf(255, kind.fins[2] * 1.3f),
		200 };
	_AddTriangle(camera, joint, tailTop, tailNotch, fin, finTip, finTip,
		triangles);
	_AddTriangle(camera, joint, tailNotch, tailBottom, fin, finTip, finTip,
		triangles);

	// The fins on its back and belly
	_AddTriangle(camera, AT(0.12f, h * 0.9f, 0), AT(-0.16f, h + 0.17f, 0),
		AT(-0.26f, h * 0.7f, -swing * 0.05f), fin, finTip, fin, triangles);
	_AddTriangle(camera, AT(0.02f, -h * 0.85f, 0), AT(-0.12f, -h - 0.09f, 0),
		AT(-0.2f, -h * 0.75f, 0), fin, finTip, fin, triangles);

	for (int32 i = 0; i < kOutline; i++) {
		int32 next = (i + 1) % kOutline;
		_AddTriangle(camera, center, outline[i], outline[next], centerColor,
			outlineColor[i], outlineColor[next], triangles);
	}

	if (kind.stripes) {
		static const float kWhite[4] = { 250, 250, 245, 255 };
		static const float kStripes[2] = { 0.16f, -0.12f };
		for (int32 s = 0; s < 2; s++) {
			float x = kStripes[s];
			float halfWidth = 0.035f;
			float y = h * 0.95f * (x < 0 ? 1 + x * 0.9f : 1);
			float bend = x < 0 ? -x * swing * 0.35f : 0;
			CubeVector a = AT(x - halfWidth, y, bend);
			CubeVector b = AT(x + halfWidth, y, bend);
			CubeVector c = AT(x + halfWidth, -y, bend);
			CubeVector d = AT(x - halfWidth, -y, bend);
			_AddTriangle(camera, a, b, c, kWhite, kWhite, kWhite, triangles);
			_AddTriangle(camera, a, c, d, kWhite, kWhite, kWhite, triangles);
		}
	}

	// The eye
	static const float kEyeWhite[4] = { 245, 245, 240, 255 };
	static const float kPupil[4] = { 15, 15, 25, 255 };
	const float eyeX = 0.32f;
	const float eyeY = h * 0.22f;
	for (int32 ring = 0; ring < 2; ring++) {
		float r = ring == 0 ? 0.055f : 0.03f;
		const float* color = ring == 0 ? kEyeWhite : kPupil;
		CubeVector eye = AT(eyeX, eyeY, 0);
		const int32 kEyePoints = 6;
		for (int32 i = 0; i < kEyePoints; i++) {
			float a = i * 2 * M_PI / kEyePoints;
			float b = (i + 1) * 2 * M_PI / kEyePoints;
			_AddTriangle(camera, eye,
				AT(eyeX + r * cosf(a), eyeY + r * sinf(a), 0),
				AT(eyeX + r * cosf(b), eyeY + r * sinf(b), 0), color, color,
				color, triangles);
		}
	}
	#undef AT
}


/*!	A bubble always faces the camera: a clear middle and a brighter rim.
*/
void
Aquarium::_AddBubble(const CubeCamera& camera, const Bubble& bubble,
	std::vector<CubeTriangle>& triangles)
{
	float wobble = sinf(bubble.phase) * 0.012f;
	CubeVector point(
		sinf(bubble.angle) * (bubble.distance + wobble) * fRadius,
		fHeight * (bubble.height - 0.5f),
		cosf(bubble.angle) * (bubble.distance - wobble) * fRadius);
	CubeVector center = camera.ToView(point);
	float r = bubble.size * fHeight;

	static const float kMiddle[4] = { 210, 235, 255, 40 };
	static const float kRim[4] = { 230, 245, 255, 150 };
	const int32 kPoints = 8;
	for (int32 i = 0; i < kPoints; i++) {
		float a = i * 2 * M_PI / kPoints;
		float b = (i + 1) * 2 * M_PI / kPoints;
		CubeVector pa = center + CubeVector(r * cosf(a), r * sinf(a), 0);
		CubeVector pb = center + CubeVector(r * cosf(b), r * sinf(b), 0);
		_AddTriangle(camera, center, pa, pb, kMiddle, kRim, kRim, triangles);
	}
	// A glint
	static const float kGlint[4] = { 255, 255, 255, 200 };
	CubeVector glint = center + CubeVector(-r * 0.35f, r * 0.35f, 0);
	_AddTriangle(camera, glint, glint + CubeVector(r * 0.25f, 0, 0),
		glint + CubeVector(0, r * 0.25f, 0), kGlint, kGlint, kGlint,
		triangles);
}


/*!	A plant is a ribbon from the sand up, swaying in the water, turned
	towards the camera.
*/
void
Aquarium::_AddPlant(const CubeCamera& camera, const Plant& plant,
	std::vector<CubeTriangle>& triangles)
{
	CubeVector root(sinf(plant.angle) * plant.distance * fRadius,
		-fHeight / 2, cosf(plant.angle) * plant.distance * fRadius);
	CubeVector sway(cosf(plant.angle), 0, -sinf(plant.angle));
	float height = plant.height * fHeight;
	float width = fHeight * 0.035f;

	const float* base = kPlantColors[plant.color][0];
	const float* tip = kPlantColors[plant.color][1];

	CubeVector left[kPlantSegments + 1];
	CubeVector right[kPlantSegments + 1];
	float colors[kPlantSegments + 1][4];
	for (int32 i = 0; i <= kPlantSegments; i++) {
		float t = (float)i / kPlantSegments;
		float bend = sinf(fTime * 1.1f + plant.phase + t * 2.2f)
			* t * t * height * 0.25f;
		CubeVector spine = camera.ToView(root + CubeVector(0, t * height, 0)
			+ sway * bend);
		float halfWidth = width * (1 - t * 0.85f) / 2;
		left[i] = spine - CubeVector(halfWidth, 0, 0);
		right[i] = spine + CubeVector(halfWidth, 0, 0);
		mix_color(base, tip, t, colors[i]);
		colors[i][3] = 255;
	}
	for (int32 i = 0; i < kPlantSegments; i++) {
		_AddTriangle(camera, left[i], right[i], right[i + 1], colors[i],
			colors[i], colors[i + 1], triangles);
		_AddTriangle(camera, left[i], right[i + 1], left[i + 1], colors[i],
			colors[i + 1], colors[i + 1], triangles);
	}
}


/*!	Light from the moving surface, wandering over the sand.
*/
void
Aquarium::_AddLight(const CubeCamera& camera, int32 index,
	std::vector<CubeTriangle>& triangles)
{
	float speed = 0.07f + index * 0.013f;
	float angle = fTime * speed + index * 2.4f;
	float distance = fRadius * (0.25f + 0.4f * (0.5f + 0.5f
		* sinf(fTime * speed * 1.7f + index)));
	float y = -fHeight / 2 + 1;
	CubeVector center(sinf(angle) * distance, y, cosf(angle) * distance);
	float r = fRadius * (0.1f + 0.04f * sinf(fTime * 0.9f + index * 1.3f));

	static const float kBright[4] = { 255, 252, 225, 70 };
	static const float kFaded[4] = { 255, 252, 225, 0 };
	CubeVector middle = camera.ToView(center);
	const int32 kPoints = 8;
	for (int32 i = 0; i < kPoints; i++) {
		float a = i * 2 * M_PI / kPoints;
		float b = (i + 1) * 2 * M_PI / kPoints;
		// A little out of round, as the waves above change
		float ra = r * (1 + 0.25f * sinf(fTime * 1.3f + i + index));
		float rb = r * (1 + 0.25f * sinf(fTime * 1.3f + i + 1 + index));
		CubeVector pa = camera.ToView(center
			+ CubeVector(ra * sinf(a), 0, ra * cosf(a)));
		CubeVector pb = camera.ToView(center
			+ CubeVector(rb * sinf(b), 0, rb * cosf(b)));
		_AddTriangle(camera, middle, pa, pb, kBright, kFaded, kFaded,
			triangles);
	}
}
