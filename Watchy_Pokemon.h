#ifndef WATCHY_POKEMON_H
#define WATCHY_POKEMON_H

#include <Watchy.h>
#include "pokemon_images.h"

#ifndef DISPLAY_WIDTH
#define DISPLAY_WIDTH  200
#endif
#ifndef DISPLAY_HEIGHT
#define DISPLAY_HEIGHT 200
#endif

class WatchyPokemon : public Watchy {
    using Watchy::Watchy;
    public:
        void drawWatchFace();
        void handleButtonPress();
    private:
        void showText(const char *l1, const char *l2 = nullptr, const char *l3 = nullptr);
        void drawFace(int faceIdx);
        void drawWtpMenu(int sel);
        void wtpMenuLoop();
        void wtpListen();
        void wtpDeleteCurrent();
};

#endif // WATCHY_POKEMON_H
