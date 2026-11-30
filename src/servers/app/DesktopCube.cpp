/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "DesktopCube.h"

#include <math.h>
#include <new>
#include <stdlib.h>

#include <Autolock.h>

#include "CubeHive.h"
#include "Desktop.h"
#include "RenderingBuffer.h"
#include "Window.h"
#include "WindowBuffer.h"
#include "WindowList.h"
#include "WindowShape.h"


// How long a turn by one side takes, and each side more
static const bigtime_t kTurnDuration = 600000;
static const bigtime_t kTurnDurationPerSide = 220000;
// Letting go of a cube turned by hand
static const bigtime_t kSettleDuration = 450000;
// The focal length, by the width of the screen: the smaller, the more
// perspective
static const float kFocalLength = 1.1f;
// How far the camera moves back when the cube is seen from afar, by its
// outer radius
static const float kZoomDistance = 0.95f;
// How much it is seen from above then, in radians
static const float kZoomPitch = 0.2f;
// Windows rise from their side by this much each, by the width of the
// screen, up to the eighth window from the back
static const float kLiftSpacing = 0.045f;
static const int32 kMaxLiftedWindows = 8;
// How see-through the walls get, to show the hive inside
static const float kWallSeeThrough = 0.5f;
// Size of a cell of the meshes that the sides and windows are drawn as, on
// the screen: within it, the texture is mapped linearly.
static const float kMeshCell = 56.0f;
static const int32 kMaxMeshCells = 20;
// One screen width dragged turns the cube by this many sides.
static const float kDragTurn = 1.25f;
static const float kMaxPitch = 0.7f;

// What is seen through the walls is lit green by the hive.
static const rgb_color kHiveTint = { 30, 150, 70, 255 };
static const uint8 kHiveTintAmount = 140;
// The walls themselves take on some of it as they turn see-through.
static const uint8 kHiveWallTint = 90;


static inline float
smooth_step(float t)
{
	return t * t * (3 - 2 * t);
}


static inline float
clamp_float(float value, float low, float high)
{
	return value < low ? low : (value > high ? high : value);
}


// #pragma mark - CubeCamera


void
CubeCamera::Set(float screenWidth, float screenHeight, float distance,
	float focalLength, float rotation, float pitch)
{
	fCenterX = screenWidth / 2;
	fCenterY = screenHeight / 2;
	fDistance = distance;
	fFocal = focalLength;
	fSinRotation = sinf(rotation);
	fCosRotation = cosf(rotation);
	fSinPitch = sinf(pitch);
	fCosPitch = cosf(pitch);
	fEye = CubeVector(0, 0, distance);
}


CubeVector
CubeCamera::Turn(const CubeVector& point) const
{
	// Around the y axis, the other way than the cube has turned, so that
	// the side it has turned to faces the camera
	float x = point.x * fCosRotation - point.z * fSinRotation;
	float z = point.x * fSinRotation + point.z * fCosRotation;

	// Then its top towards the camera
	float y = point.y * fCosPitch - z * fSinPitch;
	z = point.y * fSinPitch + z * fCosPitch;
	return CubeVector(x, y, z);
}


CubeVector
CubeCamera::ToView(const CubeVector& point) const
{
	return Turn(point);
}


bool
CubeCamera::Project(const CubeVector& view, BPoint& screen) const
{
	float depth = fDistance - view.z;
	if (depth < 1)
		return false;

	screen.x = fCenterX + fFocal * view.x / depth;
	screen.y = fCenterY - fFocal * view.y / depth;
	return true;
}


// #pragma mark - DesktopCube


DesktopCube::DesktopCube(Desktop* desktop)
	:
	fDesktop(desktop),
	fLock("desktop cube"),
	fOptions(0),
	fActive(false),
	fDragging(false),
	fSettling(false),
	fRotation(0),
	fPitch(0),
	fZoom(0),
	fStartRotation(0),
	fEndRotation(0),
	fStartPitch(0),
	fStartZoom(0),
	fStartTime(0),
	fDuration(kTurnDuration),
	fLastStep(0),
	fDragRotation(0),
	fDragPitch(0),
	fWidth(0),
	fHeight(0),
	fRadius(0),
	fTextureCount(0),
	fHive(new(std::nothrow) CubeHive),
	fWallAlpha(255)
{
}


DesktopCube::~DesktopCube()
{
	for (size_t i = 0; i < fTextures.size(); i++)
		delete fTextures[i];
	delete fHive;
}


float
DesktopCube::_Step() const
{
	return 2 * M_PI / _FaceCount();
}


int32
DesktopCube::_FaceCount() const
{
	return max_c(fDesktop->CountWorkspaces(), 1);
}


bool
DesktopCube::Turn(int32 from, int32 to, uint8 options)
{
	if ((options & kCubeEnabled) == 0 || from == to)
		return false;

	int32 faceCount = _FaceCount();
	if (faceCount < 3 || from < 0 || to < 0 || from >= faceCount
		|| to >= faceCount) {
		return false;
	}

	BAutolock _(fLock);

	const float step = _Step();
	float end;
	if (fActive) {
		// On from where it was turning to: the side of the new workspace
		// closest to that
		float base = fEndRotation;
		float target = to * step;
		float turns = roundf((base - target) / (2 * M_PI));
		end = target + turns * 2 * M_PI;
		// From a side next to it, go the short way round.
		if (fabsf(end - base) > M_PI + 0.001f)
			end += end > base ? -2 * M_PI : 2 * M_PI;
		if (fabsf(end - fEndRotation) < 0.001f)
			return true;
	} else {
		int32 delta = to - from;
		if (delta > faceCount / 2)
			delta -= faceCount;
		else if (delta < -(faceCount - 1) / 2)
			delta += faceCount;
		fRotation = from * step;
		fPitch = 0;
		fZoom = 0;
		end = fRotation + delta * step;
	}

	int32 sides = (int32)roundf(fabsf(end - fRotation) / step);
	fOptions = options;
	fStartRotation = fRotation;
	fEndRotation = end;
	fStartPitch = fPitch;
	fStartZoom = fZoom;
	fStartTime = system_time();
	fDuration = kTurnDuration + max_c(sides - 1, 0) * kTurnDurationPerSide;
	fSettling = false;
	fActive = true;
	return true;
}


void
DesktopCube::StartDrag(BPoint where, uint8 options)
{
	if ((options & kCubeEnabled) == 0 || _FaceCount() < 3)
		return;

	BAutolock _(fLock);

	if (!fActive) {
		fRotation = fDesktop->CurrentWorkspace() * _Step();
		fPitch = 0;
		fZoom = 0;
	}
	fOptions = options;
	fDragStart = where;
	fDragRotation = fRotation;
	fDragPitch = fPitch;
	fDragging = true;
	fActive = true;
	fLastStep = system_time();
}


void
DesktopCube::Drag(BPoint where)
{
	BAutolock _(fLock);
	if (!fDragging || fWidth <= 0)
		return;

	// Pulling the cube to the left brings the side on its right.
	fRotation = fDragRotation
		- (where.x - fDragStart.x) / fWidth * _Step() * kDragTurn;
	fPitch = clamp_float(fDragPitch + (where.y - fDragStart.y) / fHeight,
		-kMaxPitch, kMaxPitch);
}


int32
DesktopCube::EndDrag()
{
	BAutolock _(fLock);
	if (!fDragging)
		return -1;

	fDragging = false;

	const float step = _Step();
	float side = roundf(fRotation / step);
	int32 faceCount = _FaceCount();
	int32 workspace = ((int32)side % faceCount + faceCount) % faceCount;

	fStartRotation = fRotation;
	fEndRotation = side * step;
	fStartPitch = fPitch;
	fStartZoom = fZoom;
	fStartTime = system_time();
	fDuration = kSettleDuration;
	fSettling = true;

	return workspace != fDesktop->CurrentWorkspace() ? workspace : -1;
}


bool
DesktopCube::Step(bigtime_t now)
{
	BAutolock _(fLock);
	if (!fActive)
		return false;

	float seconds = (now - fLastStep) / 1000000.0f;
	if (fLastStep == 0 || seconds > 0.1f)
		seconds = 1 / 60.0f;
	fLastStep = now;

	if (fHive != NULL && (fOptions & kCubeHive) != 0)
		fHive->Step(seconds);

	if (fDragging) {
		// Away from the screen while it is held
		fZoom += (1 - fZoom) * min_c(1.0f, seconds * 8);
		return true;
	}

	float t = fDuration > 0 ? (float)(now - fStartTime) / fDuration : 1;
	if (t >= 1) {
			fRotation = fEndRotation;
		fPitch = 0;
		fZoom = 0;
		fActive = false;
		fSettling = false;
		return false;
	}

	float eased = smooth_step(t);
	fRotation = fStartRotation + (fEndRotation - fStartRotation) * eased;
	fPitch = fStartPitch * (1 - eased);
	if (fSettling)
		fZoom = fStartZoom * (1 - eased);
	else
		fZoom = max_c(sinf(M_PI * t), fStartZoom * (1 - t));
	return true;
}


CubeVector
DesktopCube::_OnFace(int32 face, int32 faceCount, float x, float y,
	float lift) const
{
	float angle = face * 2 * M_PI / faceCount;
	float s = sinf(angle);
	float c = cosf(angle);
	float localX = x - fWidth / 2;
	float distance = fRadius + lift;
	return CubeVector(localX * c + distance * s, fHeight / 2 - y,
		-localX * s + distance * c);
}


bool
DesktopCube::_Facing(const CubeVector& point, const CubeVector& normal) const
{
	return (fCamera.Eye() - point).Dot(normal) > 0;
}


void
DesktopCube::Prepare(const BRect& screen)
{
	BAutolock _(fLock);

	fTriangles.clear();
	fTextureCount = 0;

	fWidth = screen.Width() + 1;
	fHeight = screen.Height() + 1;
	int32 faceCount = _FaceCount();
	if (faceCount < 3)
		return;

	fRadius = fWidth / (2 * tanf(M_PI / faceCount));
	float outerRadius = fRadius / cosf(M_PI / faceCount);
	float focal = fWidth * kFocalLength;
	float distance = fRadius + focal + fZoom * outerRadius * kZoomDistance;
	fCamera.Set(fWidth, fHeight, distance, focal, fRotation,
		fPitch + kZoomPitch * fZoom);

	bool hive = fHive != NULL && (fOptions & kCubeHive) != 0;
	fWallAlpha = hive ? 255 * (1 - kWallSeeThrough * fZoom) : 255;
	fBackground = fDesktop->CurrentBackgroundColor();

	// The sides, from the back to the front
	struct Side {
		int32	face;
		float	depth;
		bool	front;
	};
	std::vector<Side> sides;
	for (int32 face = 0; face < faceCount; face++) {
		float angle = face * 2 * M_PI / faceCount;
		CubeVector center = fCamera.ToView(
			_OnFace(face, faceCount, fWidth / 2, fHeight / 2, 0));
		CubeVector normal = fCamera.Turn(
			CubeVector(sinf(angle), 0, cosf(angle)));
		Side side = { face, fCamera.Depth(center), _Facing(center, normal) };
		sides.push_back(side);
	}
	for (size_t i = 1; i < sides.size(); i++) {
		for (size_t j = i; j > 0 && sides[j].depth > sides[j - 1].depth; j--) {
			Side swap = sides[j];
			sides[j] = sides[j - 1];
			sides[j - 1] = swap;
		}
	}

	CubeVector up = fCamera.Turn(CubeVector(0, 1, 0));
	bool topFront = up.Dot(fCamera.Eye() - fCamera.ToView(
		CubeVector(0, fHeight / 2, 0))) > 0;

	bool seeThrough = fWallAlpha < 255;
	if (seeThrough || topFront)
		_AddCap(topFront ? false : true, faceCount, false);
	if (seeThrough) {
		for (size_t i = 0; i < sides.size(); i++) {
			if (!sides[i].front)
				_AddFace(sides[i].face, sides[i].face, faceCount, false);
		}
	}
	if (hive && (seeThrough || topFront))
		fHive->Collect(fCamera, fRadius, fHeight, fTriangles);
	for (size_t i = 0; i < sides.size(); i++) {
		if (sides[i].front)
			_AddFace(sides[i].face, sides[i].face, faceCount, true);
	}
	_AddCap(topFront, faceCount, true);
}


/*!	A texture for the window's buffer, and in \a frame where it is on the
	screen.
*/
CubeTexture*
DesktopCube::_TextureFor(Window* window, BRect& frame)
{
	if (window->BufferInterface() == NULL)
		return NULL;
	const WindowBuffer& buffer = window->BufferInterface()->Buffer();
	if (buffer.InitCheck() != B_OK)
		return NULL;

	frame = buffer.Frame();
	int32 width = frame.IntegerWidth() + 1;
	int32 height = frame.IntegerHeight() + 1;
	if (width <= 0 || height <= 0)
		return NULL;

	if (fTextureCount == fTextures.size()) {
		CubeTexture* texture = new(std::nothrow) CubeTexture;
		if (texture == NULL)
			return NULL;
		fTextures.push_back(texture);
	}
	CubeTexture* texture = fTextures[fTextureCount++];

	texture->bits = buffer.PixelAt((int32)frame.left, (int32)frame.top);
	texture->bytesPerRow = buffer.BytesPerRow();
	texture->width = width;
	texture->height = height;
	texture->pixelAlpha = window->IsTransparent();

	// What on each row belongs to the window: its outline leaves out the
	// corners that are cut round.
	texture->rowLeft.assign(height, width);
	texture->rowRight.assign(height, -1);
	BRegion shape(window->Shape().OpaqueRegion());
	if (window->IsTransparent())
		shape.Include(&window->TransparentRegion());
	int32 count = shape.CountRects();
	for (int32 i = 0; i < count; i++) {
		clipping_rect rect = shape.RectAtInt(i);
		int32 left = max_c(rect.left - (int32)frame.left, 0);
		int32 right = min_c(rect.right - (int32)frame.left, width - 1);
		int32 top = max_c(rect.top - (int32)frame.top, 0);
		int32 bottom = min_c(rect.bottom - (int32)frame.top, height - 1);
		for (int32 y = top; y <= bottom; y++) {
			if (left < texture->rowLeft[y])
				texture->rowLeft[y] = left;
			if (right > texture->rowRight[y])
				texture->rowRight[y] = right;
		}
	}
	return texture;
}


/*!	One side of the cube: the windows of \a workspace, which rise from it
	in their stacking order as the cube is seen from afar. From inside the
	cube, a side behind it, they are drawn the other way round.
*/
void
DesktopCube::_AddFace(int32 workspace, int32 face, int32 faceCount,
	bool front)
{
	float angle = face * 2 * M_PI / faceCount;
	CubeVector normal = fCamera.Turn(CubeVector(sinf(angle), 0, cosf(angle)));
	CubeVector center = fCamera.ToView(
		_OnFace(face, faceCount, fWidth / 2, fHeight / 2, 0));
	CubeVector toEye = fCamera.Eye() - center;
	float length = sqrtf(toEye.Dot(toEye));
	float facing = length > 0 ? toEye.Dot(normal) / length : 1;
	float brightness = front ? 0.45f + 0.55f * facing
		: 0.3f + 0.4f * -facing;

	float lift = (fOptions & kCubeLift) != 0 ? fZoom : 0;
	if (fDragging && (fOptions & kCubeLift) != 0)
		lift = max_c(lift, 0.8f);

	// The windows that can be seen, from the back to the front
	std::vector<Window*> windows;
	WindowList& list = fDesktop->WorkspaceWindows(workspace);
	for (Window* window = list.FirstWindow(); window != NULL;
			window = window->NextWindow(workspace)) {
		if (window->IsHidden() || !window->IsBufferReady()
			|| window->TopLayerStackWindow() != window) {
			continue;
		}
		windows.push_back(window);
	}

	// Without a window covering the whole side (normally the desktop's),
	// it is filled with the workspace's colour.
	bool covered = false;
	if (!windows.empty()) {
		const BRect& bounds = windows[0]->Shape().Bounds();
		covered = bounds.left <= 0 && bounds.top <= 0
			&& bounds.right >= fWidth - 1 && bounds.bottom >= fHeight - 1;
	}

	uint8 alpha = (uint8)fWallAlpha;
	float spacing = fWidth * kLiftSpacing * lift;

	int32 count = (int32)windows.size();
	for (int32 n = 0; n < count + 1; n++) {
		// From inside the cube, the window in front is furthest away.
		int32 index = front ? n - 1 : count - 1 - n;
		if (index == -1 || index == count) {
			if (covered)
				continue;
			CubeVector corners[4] = {
				_OnFace(face, faceCount, 0, 0, 0),
				_OnFace(face, faceCount, fWidth, 0, 0),
				_OnFace(face, faceCount, fWidth, fHeight, 0),
				_OnFace(face, faceCount, 0, fHeight, 0)
			};
			rgb_color color = fBackground;
			_AddQuad(corners, NULL, 0, 0, brightness, alpha, !front, color);
			continue;
		}

		Window* window = windows[index];
		BRect frame;
		CubeTexture* texture = _TextureFor(window, frame);
		if (texture == NULL)
			continue;

		float height = index == 0 && covered ? 0
			: spacing * min_c(index + (covered ? 0 : 1), kMaxLiftedWindows);
		CubeVector corners[4] = {
			_OnFace(face, faceCount, frame.left, frame.top, height),
			_OnFace(face, faceCount, frame.right + 1, frame.top, height),
			_OnFace(face, faceCount, frame.right + 1, frame.bottom + 1,
				height),
			_OnFace(face, faceCount, frame.left, frame.bottom + 1, height)
		};
		_AddQuad(corners, texture, texture->width, texture->height,
			brightness, alpha, !front, fBackground);
	}
}


/*!	The top or bottom of the cube: the hive's metal floor, and the dark,
	green-lit ceiling over it.
*/
void
DesktopCube::_AddCap(bool top, int32 faceCount, bool front)
{
	bool hive = fHive != NULL && (fOptions & kCubeHive) != 0;
	if (front && !top)
		return;
	if (!hive && !front)
		return;

	float y = top ? fHeight / 2 : -fHeight / 2;
	float outerRadius = fRadius / cosf(M_PI / faceCount);

	std::vector<CubeVector> corners;
	for (int32 i = 0; i < faceCount; i++) {
		float angle = (i + 0.5f) * 2 * M_PI / faceCount;
		corners.push_back(CubeVector(outerRadius * sinf(angle), y,
			outerRadius * cosf(angle)));
	}

	float red, green, blue, alpha;
	if (top) {
		if (hive) {
			// Dark, with the green of the hive showing through
			red = 25; green = 70; blue = 40;
			alpha = front ? 120 : 90;
		} else {
			red = fBackground.red * 0.6f;
			green = fBackground.green * 0.6f;
			blue = fBackground.blue * 0.6f;
			alpha = 255;
		}
	} else {
		// Dark metal
		red = 30; green = 38; blue = 34;
		alpha = 255;
	}

	CubeVector center = fCamera.ToView(CubeVector(0, y, 0));
	BPoint centerPoint;
	if (!fCamera.Project(center, centerPoint))
		return;

	for (int32 i = 0; i < faceCount; i++) {
		BPoint a, b;
		if (!fCamera.Project(fCamera.ToView(corners[i]), a)
			|| !fCamera.Project(fCamera.ToView(corners[(i + 1) % faceCount]),
				b)) {
			continue;
		}

		CubeTriangle triangle;
		triangle.texture = NULL;
		triangle.tintAmount = 0;
		CubeVertex* v = triangle.vertices;
		v[0].point = centerPoint;
		v[1].point = a;
		v[2].point = b;
		for (int32 k = 0; k < 3; k++) {
			// Lighter in the middle
			float light = k == 0 ? 1.0f : 0.75f;
			v[k].red = red * light;
			v[k].green = green * light;
			v[k].blue = blue * light;
			v[k].alpha = alpha;
			v[k].u = v[k].v = 0;
		}
		triangle.top = min_c(min_c(a.y, b.y), centerPoint.y);
		triangle.bottom = max_c(max_c(a.y, b.y), centerPoint.y);
		fTriangles.push_back(triangle);
	}
}


/*!	A flat quadrangle in the cube's space, as a mesh of triangles that is
	fine enough on the screen that mapping the texture linearly inside each
	of them looks right.
*/
void
DesktopCube::_AddQuad(const CubeVector* corners, const CubeTexture* texture,
	float textureWidth, float textureHeight, float brightness, uint8 alpha,
	bool inside, rgb_color fallback)
{
	BPoint projected[4];
	CubeVector view[4];
	for (int32 i = 0; i < 4; i++) {
		view[i] = fCamera.ToView(corners[i]);
		if (!fCamera.Project(view[i], projected[i]))
			return;
	}

	float across = max_c(
		sqrtf((projected[1].x - projected[0].x) * (projected[1].x - projected[0].x)
			+ (projected[1].y - projected[0].y) * (projected[1].y - projected[0].y)),
		sqrtf((projected[2].x - projected[3].x) * (projected[2].x - projected[3].x)
			+ (projected[2].y - projected[3].y) * (projected[2].y - projected[3].y)));
	float down = max_c(
		sqrtf((projected[3].x - projected[0].x) * (projected[3].x - projected[0].x)
			+ (projected[3].y - projected[0].y) * (projected[3].y - projected[0].y)),
		sqrtf((projected[2].x - projected[1].x) * (projected[2].x - projected[1].x)
			+ (projected[2].y - projected[1].y) * (projected[2].y - projected[1].y)));

	// Seen from the side, the depth changes most across a cell.
	int32 columns = clamp_float(ceilf(across / kMeshCell), 1, kMaxMeshCells);
	int32 rows = clamp_float(ceilf(down / kMeshCell), 1, kMaxMeshCells);

	BPoint points[(kMaxMeshCells + 1) * (kMaxMeshCells + 1)];
	for (int32 row = 0; row <= rows; row++) {
		float t = (float)row / rows;
		CubeVector left = view[0] + (view[3] - view[0]) * t;
		CubeVector right = view[1] + (view[2] - view[1]) * t;
		for (int32 column = 0; column <= columns; column++) {
			float s = (float)column / columns;
			if (!fCamera.Project(left + (right - left) * s,
					points[row * (columns + 1) + column])) {
				return;
			}
		}
	}

	CubeTriangle triangle;
	triangle.texture = texture;
	triangle.tint = kHiveTint;
	triangle.tintAmount = 0;
	if ((fOptions & kCubeHive) != 0 && fHive != NULL) {
		triangle.tintAmount = inside ? kHiveTintAmount
			: (uint8)(kHiveWallTint * fZoom);
	}

	float shade = clamp_float(brightness, 0, 1) * 255;

	for (int32 row = 0; row < rows; row++) {
		for (int32 column = 0; column < columns; column++) {
			const BPoint* corner = &points[row * (columns + 1) + column];
			const BPoint quad[4] = { corner[0], corner[1],
				corner[columns + 2], corner[columns + 1] };
			float u0 = textureWidth * column / columns;
			float u1 = textureWidth * (column + 1) / columns;
			float v0 = textureHeight * row / rows;
			float v1 = textureHeight * (row + 1) / rows;
			const float us[4] = { u0, u1, u1, u0 };
			const float vs[4] = { v0, v0, v1, v1 };

			static const int32 kHalves[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
			for (int32 half = 0; half < 2; half++) {
				float top = 1e9f, bottom = -1e9f;
				for (int32 k = 0; k < 3; k++) {
					int32 index = kHalves[half][k];
					CubeVertex& vertex = triangle.vertices[k];
					vertex.point = quad[index];
					vertex.u = us[index];
					vertex.v = vs[index];
					if (texture != NULL) {
						vertex.red = shade;
						vertex.green = vertex.blue = 0;
					} else {
						vertex.red = fallback.red * shade / 255;
						vertex.green = fallback.green * shade / 255;
						vertex.blue = fallback.blue * shade / 255;
					}
					vertex.alpha = alpha;
					top = min_c(top, vertex.point.y);
					bottom = max_c(bottom, vertex.point.y);
				}
				triangle.top = top;
				triangle.bottom = bottom;
				fTriangles.push_back(triangle);
			}
		}
	}
}


// #pragma mark - drawing


void
DesktopCube::DrawBand(RenderingBuffer* target, const clipping_rect& band)
	const
{
	_DrawBackground(target, band);

	for (size_t i = 0; i < fTriangles.size(); i++) {
		const CubeTriangle& triangle = fTriangles[i];
		if (triangle.bottom < band.top || triangle.top > band.bottom + 1)
			continue;
		_DrawTriangle(target, triangle, band);
	}
}


/*!	Behind the cube: the workspace's colour, darkened towards the bottom,
	like a room the cube stands in.
*/
void
DesktopCube::_DrawBackground(RenderingBuffer* target,
	const clipping_rect& band) const
{
	uint8* bits = (uint8*)target->Bits();
	uint32 bytesPerRow = target->BytesPerRow();
	float height = max_c(fHeight, 1.0f);
	bool hive = fHive != NULL && (fOptions & kCubeHive) != 0;

	for (int32 y = band.top; y <= band.bottom; y++) {
		float t = y / height;
		uint32 pixel;
		if (hive) {
			// The dark the hive floats in, a little green near the middle
			float glow = 1 - fabsf(t - 0.55f) * 1.6f;
			glow = glow < 0 ? 0 : glow;
			pixel = (uint32)(6 + 8 * glow) | ((uint32)(10 + 26 * glow) << 8)
				| ((uint32)(6 + 10 * glow) << 16) | (255UL << 24);
		} else {
			float light = 0.42f - 0.32f * t;
			pixel = (uint32)(fBackground.blue * light)
				| ((uint32)(fBackground.green * light) << 8)
				| ((uint32)(fBackground.red * light) << 16) | (255UL << 24);
		}
		uint32* dst = (uint32*)(bits + y * bytesPerRow) + band.left;
		for (int32 x = band.left; x <= band.right; x++)
			*dst++ = pixel;
	}
}


static inline float
cube_edge_x(const BPoint& a, const BPoint& b, float y)
{
	if (b.y == a.y)
		return a.x;
	return a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y);
}


/*!	Draws a triangle within the band: a textured one sampled from a window
	with its outline, brightness and see-through, or one shaded with the
	colours of its corners.
*/
void
DesktopCube::_DrawTriangle(RenderingBuffer* target,
	const CubeTriangle& triangle, const clipping_rect& band) const
{
	const CubeVertex* v = triangle.vertices;
	const float x0 = v[0].point.x;
	const float y0 = v[0].point.y;
	const float dx1 = v[1].point.x - x0;
	const float dy1 = v[1].point.y - y0;
	const float dx2 = v[2].point.x - x0;
	const float dy2 = v[2].point.y - y0;
	const float determinant = dx1 * dy2 - dx2 * dy1;
	if (fabsf(determinant) < 0.01f)
		return;

	// How a value at the corners changes along the screen
	#define GRADIENT(field, perX, perY) \
		const float perX = ((v[1].field - v[0].field) * dy2 \
			- (v[2].field - v[0].field) * dy1) / determinant; \
		const float perY = ((v[2].field - v[0].field) * dx1 \
			- (v[1].field - v[0].field) * dx2) / determinant;

	GRADIENT(u, uPerX, uPerY)
	GRADIENT(v, vPerX, vPerY)
	GRADIENT(red, redPerX, redPerY)
	GRADIENT(green, greenPerX, greenPerY)
	GRADIENT(blue, bluePerX, bluePerY)
	GRADIENT(alpha, alphaPerX, alphaPerY)
	#undef GRADIENT

	int32 a = 0, b = 1, c = 2;
	if (v[b].point.y < v[a].point.y) {
		int32 swap = a; a = b; b = swap;
	}
	if (v[c].point.y < v[b].point.y) {
		int32 swap = b; b = c; c = swap;
	}
	if (v[b].point.y < v[a].point.y) {
		int32 swap = a; a = b; b = swap;
	}
	const BPoint& top = v[a].point;
	const BPoint& middle = v[b].point;
	const BPoint& bottom = v[c].point;

	const int32 targetWidth = target->Width();
	int32 firstRow = max_c((int32)ceilf(top.y - 0.5f), band.top);
	int32 lastRow = min_c((int32)ceilf(bottom.y - 0.5f) - 1, band.bottom);

	uint8* bits = (uint8*)target->Bits();
	const uint32 bytesPerRow = target->BytesPerRow();
	const CubeTexture* texture = triangle.texture;
	const uint32 tintAmount = triangle.tintAmount;
	const uint32 tintRed = triangle.tint.red * tintAmount;
	const uint32 tintGreen = triangle.tint.green * tintAmount;
	const uint32 tintBlue = triangle.tint.blue * tintAmount;

	for (int32 y = firstRow; y <= lastRow; y++) {
		float centerY = y + 0.5f;
		float longX = cube_edge_x(top, bottom, centerY);
		float shortX = centerY < middle.y ? cube_edge_x(top, middle, centerY)
			: cube_edge_x(middle, bottom, centerY);
		float leftX = min_c(longX, shortX);
		float rightX = max_c(longX, shortX);

		int32 first = max_c((int32)ceilf(leftX - 0.5f), max_c(band.left, 0));
		int32 last = min_c((int32)ceilf(rightX - 0.5f) - 1,
			min_c(band.right, targetWidth - 1));
		if (first > last)
			continue;

		const float offsetX = first + 0.5f - x0;
		const float offsetY = centerY - y0;
		float alpha = v[0].alpha + offsetX * alphaPerX + offsetY * alphaPerY;
		uint8* dst = bits + y * bytesPerRow + first * 4;

		if (texture == NULL) {
			float red = v[0].red + offsetX * redPerX + offsetY * redPerY;
			float green = v[0].green + offsetX * greenPerX
				+ offsetY * greenPerY;
			float blue = v[0].blue + offsetX * bluePerX + offsetY * bluePerY;
			for (int32 x = first; x <= last; x++, dst += 4) {
				int32 cover = clamp_float(alpha, 0, 255);
				int32 inverse = 255 - cover;
				dst[0] = (clamp_float(blue, 0, 255) * cover
					+ dst[0] * inverse) / 255;
				dst[1] = (clamp_float(green, 0, 255) * cover
					+ dst[1] * inverse) / 255;
				dst[2] = (clamp_float(red, 0, 255) * cover
					+ dst[2] * inverse) / 255;
				red += redPerX;
				green += greenPerX;
				blue += bluePerX;
				alpha += alphaPerX;
			}
			continue;
		}

		// The brightness is in the red channel, and doesn't change across
		// a triangle of one side.
		const uint32 shade = (uint32)clamp_float(v[0].red, 0, 255);
		const uint32 opacity = (uint32)clamp_float(alpha, 0, 255);

		// In 1/65536 of a pixel, less half a pixel to find the four
		// around it
		float u = v[0].u + offsetX * uPerX + offsetY * uPerY - 0.5f;
		float vv = v[0].v + offsetX * vPerX + offsetY * vPerY - 0.5f;
		int32 fixedU = (int32)(u * 65536);
		int32 fixedV = (int32)(vv * 65536);
		const int32 stepU = (int32)(uPerX * 65536);
		const int32 stepV = (int32)(vPerX * 65536);

		const int32 width = texture->width;
		const int32 height = texture->height;
		const int32* rowLeft = &texture->rowLeft[0];
		const int32* rowRight = &texture->rowRight[0];

		for (int32 x = first; x <= last; x++, dst += 4, fixedU += stepU,
				fixedV += stepV) {
			const int32 sourceX = fixedU >> 16;
			const int32 sourceY = fixedV >> 16;
			if (sourceX < -1 || sourceX >= width || sourceY < -1
				|| sourceY >= height) {
				continue;
			}

			const uint32 fractionX = (fixedU >> 10) & 63;
			const uint32 fractionY = (fixedV >> 10) & 63;
			const uint32 weights[4] = {
				(64 - fractionX) * (64 - fractionY),
				fractionX * (64 - fractionY),
				(64 - fractionX) * fractionY,
				fractionX * fractionY
			};

			uint32 sum[3] = { 0, 0, 0 };
			uint32 cover = 0;
			for (int32 k = 0; k < 4; k++) {
				int32 sx = sourceX + (k & 1);
				int32 sy = sourceY + (k >> 1);
				if (sy < 0 || sy >= height || sx < rowLeft[sy]
					|| sx > rowRight[sy]) {
					continue;
				}
				const uint8* src = texture->bits
					+ (intptr_t)sy * texture->bytesPerRow + sx * 4;
				uint32 weight = weights[k];
				if (texture->pixelAlpha)
					weight = weight * src[3] / 255;
				sum[0] += src[0] * weight;
				sum[1] += src[1] * weight;
				sum[2] += src[2] * weight;
				cover += weight;
			}
			if (cover == 0)
				continue;

			// The colour, its brightness and the water in front of it
			uint32 color[3];
			for (int32 k = 0; k < 3; k++)
				color[k] = sum[k] / cover * shade / 255;
			if (tintAmount != 0) {
				color[0] = (color[0] * (255 - tintAmount) + tintBlue) / 255;
				color[1] = (color[1] * (255 - tintAmount) + tintGreen) / 255;
				color[2] = (color[2] * (255 - tintAmount) + tintRed) / 255;
			}

			// 4096 is full coverage
			uint32 alphaOut = (cover >> 4) * opacity / 255;
			if (alphaOut >= 255) {
				dst[0] = color[0];
				dst[1] = color[1];
				dst[2] = color[2];
			} else {
				uint32 inverse = 255 - alphaOut;
				dst[0] = (color[0] * alphaOut + dst[0] * inverse) / 255;
				dst[1] = (color[1] * alphaOut + dst[1] * inverse) / 255;
				dst[2] = (color[2] * alphaOut + dst[2] * inverse) / 255;
			}
		}
	}
}
