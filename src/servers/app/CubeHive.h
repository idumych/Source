/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef CUBE_HIVE_H
#define CUBE_HIVE_H


#include <vector>

#include "DesktopCube.h"


/*!	What is inside the desktop cube: a cyborg hive. Cyborgs patrol its
	metal floor, sweeping the beams of their eyes around, among pillars and
	a glowing core, in drifting green fog. It is in the cube's space, and
	turns with it.
*/
class CubeHive {
public:
								CubeHive();

			void				Step(float seconds);

			// Adds what can be seen, from the back to the front, for a cube
			// whose sides are \a radius from its axis and \a height high.
			void				Collect(const CubeCamera& camera, float radius,
									float height,
									std::vector<CubeTriangle>& triangles);

private:
			struct Cyborg {
				CubeVector		position;
				CubeVector		heading;
				CubeVector		target;
				float			speed;
				float			size;
				float			stride;
				float			pause;
				float			scan;
				float			scanSpeed;
			};
			struct Fog {
				float			angle;
				float			distance;
				float			height;
				float			size;
				float			drift;
				float			phase;
			};
			struct Item {
				float			depth;
				int32			kind;
				int32			index;
			};

			float				_Random();
			CubeVector			_RandomFloorPoint();
			void				_Place(float radius, float height);

			void				_AddTriangle(const CubeCamera& camera,
									const CubeVector& a, const CubeVector& b,
									const CubeVector& c, const float* colorA,
									const float* colorB, const float* colorC,
									std::vector<CubeTriangle>& triangles);
			void				_AddQuad(const CubeCamera& camera,
									const CubeVector& a, const CubeVector& b,
									const CubeVector& c, const CubeVector& d,
									const float* colorTop,
									const float* colorBottom,
									std::vector<CubeTriangle>& triangles);
			void				_AddBeam(const CubeCamera& camera,
									const CubeVector& from,
									const CubeVector& to, float width,
									const float* colorFrom,
									const float* colorTo,
									std::vector<CubeTriangle>& triangles);

			void				_AddFloor(const CubeCamera& camera,
									std::vector<CubeTriangle>& triangles);
			void				_AddCyborg(const CubeCamera& camera,
									const Cyborg& cyborg,
									std::vector<CubeTriangle>& triangles);
			void				_AddFog(const CubeCamera& camera,
									const Fog& fog,
									std::vector<CubeTriangle>& triangles);
			void				_AddPillar(const CubeCamera& camera,
									int32 index,
									std::vector<CubeTriangle>& triangles);
			void				_AddCore(const CubeCamera& camera,
									std::vector<CubeTriangle>& triangles);

private:
			uint32				fSeed;
			float				fTime;
			float				fRadius;
			float				fHeight;
			bool				fPlaced;
			std::vector<Cyborg>	fCyborgs;
			std::vector<Fog>	fFog;
			std::vector<Item>	fItems;
};


#endif	// CUBE_HIVE_H
