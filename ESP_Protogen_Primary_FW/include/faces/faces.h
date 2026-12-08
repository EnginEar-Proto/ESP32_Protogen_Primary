#ifndef FACES_H
#define FACES_H

typedef struct
{
    unsigned int 	 width;
    unsigned int 	 height;
    unsigned int 	 bytes_per_pixel; /* 2:RGB16, 3:RGB, 4:RGBA */ 
    unsigned char	 pixel_data[16 * 16 * 3 + 1];
} face_bitmap;

face_bitmap 

#endif /* FACES_H */
