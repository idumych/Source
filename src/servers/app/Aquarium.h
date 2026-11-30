/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef AQUARIUM_H
#define AQUARIUM_H


#include <vector>

#include "DesktopCube.h"


/*!	What lives inside the desktop cube: fish that swim around, plants that
	sway on the sand, bubbles rising, and the light from the water's surface
	moving over the floor. It is in the cube's space, and turns with it.
*/
class Aquarium {
public:
								Aquarium();

			void				Step(float seconds);

			// Adds what can be seen, from the back to the front, for a cube
			// whose sides are \a radius from its axis and \a height high.
			void				Collect(const CubeCamera& camera, float radius,
									float height, int32 sides,
									std::vector<CubeTriangle>& triangles);

private:
			struct Fish {
				CubeVector		position;
				CubeVector		heading;
				CubeVector		target;
				float			speed;
				float			size;
				float			phase;
				float			retarget;
				int32			kind;
			};
			struct Bubble {
				float			angle;
				float			distance;
				float			height;
				float			speed;
				float			size;
				float			phase;
			};
			struct Plant {
				float			angle;
				float			distance;
				float			height;
				float			phase;
				int32			color;
			};
			struct Item {
				float			depth;
				int32			kind;
				int32			index;
			};

			float				_Random();
			CubeVector			_RandomPoint();
			void				_Place(float radius, float height);

			void				_AddTriangle(const CubeCamera& camera,
									const CubeVector& a, const CubeVector& b,
									const CubeVector& c, const float* colorA,
									const float* colorB, const float* colorC,
									std::vector<CubeTriangle>& triangles);
			void				_Haze(const CubeCamera& camera,
									const CubeVector& point, const float* in,
									float* out) const;

			void				_AddFish(const CubeCamera& camera,
									const Fish& fish,
									std::vector<CubeTriangle>& triangles);
			void				_AddBubble(const CubeCamera& camera,
									const Bubble& bubble,
									std::vector<CubeTriangle>& triangles);
			void				_AddPlant(const CubeCamera& camera,
									const Plant& plant,
									std::vector<CubeTriangle>& triangles);
			void				_AddLight(const CubeCamera& camera,
									int32 index,
									std::vector<CubeTriangle>& triangles);

private:
			uint32				fSeed;
			float				fTime;
			float				fRadius;
			float				fHeight;
			bool				fPlaced;
			std::vector<Fish>	fFish;
			std::vector<Bubble>	fBubbles;
			std::vector<Plant>	fPlants;
			std::vector<Item>	fItems;
};


#endif	// AQUARIUM_H
