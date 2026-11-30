/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef DESKTOP_CUBE_H
#define DESKTOP_CUBE_H


#include <vector>

#include <GraphicsDefs.h>
#include <Locker.h>
#include <OS.h>
#include <Point.h>
#include <Rect.h>
#include <Region.h>


class Aquarium;
class Desktop;
class RenderingBuffer;
class Window;


// Settings of the desktop cube, as bits (AS_SET_COMPOSITED_CUBE)
enum {
	kCubeEnabled	= 0x01,
	kCubeAquarium	= 0x02,
	kCubeLift		= 0x04
};


struct CubeVector {
	float	x, y, z;

	CubeVector() : x(0), y(0), z(0) {}
	CubeVector(float _x, float _y, float _z) : x(_x), y(_y), z(_z) {}

	CubeVector operator+(const CubeVector& o) const
		{ return CubeVector(x + o.x, y + o.y, z + o.z); }
	CubeVector operator-(const CubeVector& o) const
		{ return CubeVector(x - o.x, y - o.y, z - o.z); }
	CubeVector operator*(float f) const
		{ return CubeVector(x * f, y * f, z * f); }
	float Dot(const CubeVector& o) const
		{ return x * o.x + y * o.y + z * o.z; }
};


/*!	Where the cube is, and where it is looked at from. Points are given in
	the cube's own space, in pixels: the axis it turns around is the y axis,
	pointing up, and the face of the first workspace looks along z when the
	cube hasn't turned. */
class CubeCamera {
public:
			void				Set(float screenWidth, float screenHeight,
									float distance, float focalLength,
									float rotation, float pitch);

			// To the camera's space (looking along -z)
			CubeVector			ToView(const CubeVector& point) const;
			// Turned like the cube, but not moved
			CubeVector			Turn(const CubeVector& direction) const;
			// To the screen; false if the point is behind the camera
			bool				Project(const CubeVector& view,
									BPoint& screen) const;
			float				Depth(const CubeVector& view) const
									{ return fDistance - view.z; }

			const CubeVector&	Eye() const { return fEye; }

private:
			float				fCenterX;
			float				fCenterY;
			float				fDistance;
			float				fFocal;
			float				fSinRotation;
			float				fCosRotation;
			float				fSinPitch;
			float				fCosPitch;
			CubeVector			fEye;
};


/*!	What a textured triangle samples: a window's buffer, and on each row
	the part of it that belongs to the window. */
struct CubeTexture {
	const uint8*		bits;
	uint32				bytesPerRow;
	int32				width;
	int32				height;
	// Inclusive, -1/-2 for a row with nothing in it
	std::vector<int32>	rowLeft;
	std::vector<int32>	rowRight;
	// Where the window can be seen through, its pixels' alpha counts.
	bool				pixelAlpha;
};


struct CubeVertex {
	BPoint				point;
	float				u, v;
	float				red, green, blue, alpha;
		// 0 to 255; a textured triangle uses alpha and red as its
		// brightness only
};


struct CubeTriangle {
	CubeVertex			vertices[3];
	const CubeTexture*	texture;
	// Mixed into a textured triangle: water in front of what is in it
	rgb_color			tint;
	uint8				tintAmount;
	float				top;
	float				bottom;
};


/*!	The desktop cube: the workspaces as the sides of a cube (or of a prism,
	with more than four), which turns from one to the other. While it turns,
	it is seen from further away, the windows rise from its sides in their
	stacking order, and through its walls an aquarium can be seen inside.

	Desktop starts a turn when the workspace changes, and the cube can be
	turned by hand, Control-Alt-dragging the desktop. The compositor draws
	it instead of the windows while it is active, every frame, in bands:
	Prepare() with the window lock held, then DrawBand() from each thread.
*/
class DesktopCube {
public:
								DesktopCube(Desktop* desktop);
								~DesktopCube();

			// The workspace changes from \a from to \a to. Starts a turn
			// and returns true if the cube is turned on.
			bool				Turn(int32 from, int32 to, uint8 options);

			// Control-Alt-dragging the desktop
			void				StartDrag(BPoint where, uint8 options);
			void				Drag(BPoint where);
			// Returns the workspace to change to, or -1
			int32				EndDrag();
			bool				IsDragging() const { return fDragging; }

			bool				IsActive() const { return fActive; }
			// Moves the animation on; returns whether it is still active,
			// and needs the next frame.
			bool				Step(bigtime_t now);

			// The window lock must be held at least for reading.
			void				Prepare(const BRect& screen);
			void				DrawBand(RenderingBuffer* target,
									const clipping_rect& band) const;

private:
			struct WindowQuad;

			float				_Step() const;
			int32				_FaceCount() const;
			void				_AddFace(int32 workspace, int32 face,
									int32 faceCount, bool front);
			void				_AddCap(bool top, int32 faceCount,
									bool front);
			void				_AddQuad(const CubeVector* corners,
									const CubeTexture* texture,
									float textureWidth, float textureHeight,
									float brightness, uint8 alpha,
									bool inside, rgb_color fallback);
			CubeTexture*		_TextureFor(Window* window, BRect& frame);
			bool				_Facing(const CubeVector& point,
									const CubeVector& normal) const;
			CubeVector			_OnFace(int32 face, int32 faceCount,
									float x, float y, float lift) const;

			void				_DrawBackground(RenderingBuffer* target,
									const clipping_rect& band) const;
			void				_DrawTriangle(RenderingBuffer* target,
									const CubeTriangle& triangle,
									const clipping_rect& band) const;

private:
			Desktop*			fDesktop;
			BLocker				fLock;

			uint8				fOptions;
			bool				fActive;
			bool				fDragging;
			bool				fSettling;

			// The animation: the cube turns from fStartRotation to
			// fEndRotation, in radians, from fStartTime for fDuration.
			float				fRotation;
			float				fPitch;
			float				fZoom;
			float				fStartRotation;
			float				fEndRotation;
			float				fStartPitch;
			float				fStartZoom;
			bigtime_t			fStartTime;
			bigtime_t			fDuration;
			bigtime_t			fLastStep;

			BPoint				fDragStart;
			float				fDragRotation;
			float				fDragPitch;

			float				fWidth;
			float				fHeight;
			float				fRadius;
			CubeCamera			fCamera;
			std::vector<CubeTriangle>
								fTriangles;
			std::vector<CubeTexture*>
								fTextures;
			size_t				fTextureCount;
			Aquarium*			fAquarium;
			rgb_color			fBackground;
			float				fWallAlpha;
};


#endif	// DESKTOP_CUBE_H
