// Shows CUI's software pictures (cmake/Cui.cmake puts this in place of cui_app_cocoa.m's cui__plat_present). CUI hands every
// changed frame to Core Animation as a new CGImage, which converts the whole window's colours on the CPU: 12 ms and three
// copies of the window at 1800x1520. Here the window is a grid of layers with an IOSurface each. Only the ones with a change
// are copied, and the window server converts the colours on the GPU, without a GPU context, and its memory, in this process.
// Live pictures have a layer of their own behind the grid, which the window server also stretches
#include "cui_sw_window.h"
#include "platform/cui_platform.h"

#import <Cocoa/Cocoa.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#include <sys/mman.h>

enum { kTileW = 512, kTileH = 256 };       // pixels: 512 KB, a whole number of memory pages
enum { kManyTiles = 16 };                   // from here on they are copied on several cores
static const double kSpareS = 1;           // unused surfaces are kept this long for the next frame

@interface ETVRTile : CALayer
@property (nonatomic, strong) id surface;   // the IOSurface it shows
@property (nonatomic) cui_texture texture;  // of a live picture
@property (nonatomic) unsigned version;
@property (nonatomic) int place;             // in the grid
@end
@implementation ETVRTile
@end

@interface ETVRTiles : CALayer
@end
@implementation ETVRTiles {
    NSMutableArray<ETVRTile *> *_tiles;    // rows from the top
    NSMutableArray<ETVRTile *> *_under;    // live pictures
    NSMutableArray *_spare;                // surfaces without a tile. The window server may still read the newer ones
    int _columns, _rows, _changed;
    NSTimer *_trim;
}

- (void)fitWidth:(int)w height:(int)h scale:(CGFloat)scale {
    const int columns = (w + kTileW - 1) / kTileW, rows = (h + kTileH - 1) / kTileH;
    if (columns == _columns && rows == _rows && scale == self.contentsScale && _tiles) return;
    if (!_spare) {
        _spare = [NSMutableArray array];
        _under = [NSMutableArray array];
    }
    if (!_tiles) _tiles = [NSMutableArray array];
    while ((int)_tiles.count > columns * rows) {
        [_tiles.lastObject removeFromSuperlayer];
        [_tiles removeLastObject];
    }
    for (int i = 0; i < columns * rows; i++) {
        if ((int)_tiles.count == i) {
            ETVRTile *added = [ETVRTile layer];
            added.opaque = YES;
            [self addSublayer:added];
            [_tiles addObject:added];
        }
        ETVRTile *tile = _tiles[(NSUInteger)i];  // the same one as before: with only another scale, nothing is drawn again
        tile.contentsScale = scale;
        tile.frame = CGRectMake(i % columns * kTileW / scale, i / columns * kTileH / scale, kTileW / scale, kTileH / scale);
    }
    self.contentsScale = scale;
    _columns = columns;
    _rows = rows;
}

- (id)freeSurfaceWithWidth:(int)w height:(int)h {
    for (NSUInteger i = 0; i < _spare.count; i++) {
        id surface = _spare[i];
        const IOSurfaceRef s = (__bridge IOSurfaceRef)surface;
        if (IOSurfaceGetWidth(s) != (size_t)w || IOSurfaceGetHeight(s) != (size_t)h || IOSurfaceIsInUse(s)) continue;
        [_spare removeObjectAtIndex:i];
        return surface;
    }
    NSDictionary *like = @{ (id)kIOSurfaceWidth : @(w), (id)kIOSurfaceHeight : @(h), (id)kIOSurfaceBytesPerElement : @4,
                            (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA') };
    id surface = (__bridge_transfer id)IOSurfaceCreate((__bridge CFDictionaryRef)like);
    if (surface) IOSurfaceSetValue((__bridge IOSurfaceRef)surface, kIOSurfaceColorSpace, kCGColorSpaceSRGB);
    return surface;
}

- (void)give:(ETVRTile *)tile surface:(id)surface {
    tile.contents = surface;
    if (tile.surface) [_spare addObject:tile.surface];
    tile.surface = surface;
    _changed++;
}

- (void)showUnder:(const cui__sw_under *)under count:(int)count scale:(CGFloat)scale {
    while ((int)_under.count > count) {
        [_under.lastObject removeFromSuperlayer];
        [_under removeLastObject];
    }
    for (int i = 0; i < count; i++) {
        const cui__sw_under *u = &under[i];
        if ((int)_under.count == i) {
            ETVRTile *layer = [ETVRTile layer];
            layer.opaque = YES;
            layer.zPosition = -1;
            [self addSublayer:layer];
            [_under addObject:layer];
        }
        ETVRTile *layer = _under[(NSUInteger)i];
        const CGFloat left = u->rect[0] / scale, top = u->rect[1] / scale;
        layer.frame = CGRectMake(left, top, u->rect[2] / scale - left, u->rect[3] / scale - top);
        layer.contentsRect = CGRectMake(u->uv[0], u->uv[1], u->uv[2] - u->uv[0], u->uv[3] - u->uv[1]);
        if (layer.surface && layer.texture == u->texture && layer.version == u->version) continue;
        const id surface = [self freeSurfaceWithWidth:u->w height:u->h];
        if (!surface) continue;
        const IOSurfaceRef target = (__bridge IOSurfaceRef)surface;
        IOSurfaceLock(target, 0, NULL);
        for (int y = 0; y < u->h; y++) {
            uint8_t *to = (uint8_t *)IOSurfaceGetBaseAddress(target) + (size_t)y * IOSurfaceGetBytesPerRow(target);
            const uint8_t *from = u->rgba + (size_t)y * (size_t)u->w * 4;
            for (int x = 0; x < u->w; x++, to += 4, from += 4) {
                to[0] = from[2];
                to[1] = from[1];
                to[2] = from[0];
                to[3] = 255;
            }
        }
        IOSurfaceUnlock(target, 0, NULL);
        [self give:layer surface:surface];
        layer.texture = u->texture;
        layer.version = u->version;
    }
}

// The changed parts of the window, in pixels: x0, y0, x1, y1
- (void)showPixels:(const uint8_t *)bgra width:(int)w height:(int)h stride:(int)stride parts:(const int (*)[4])parts count:(int)count {
    NSMutableArray<ETVRTile *> *tiles = [NSMutableArray array];
    NSMutableArray *surfaces = [NSMutableArray array];
    for (int i = 0; i < _rows * _columns; i++) {
        const int left = i % _columns * kTileW, top = i / _columns * kTileH;
        const int wide = MIN(kTileW, w - left), high = MIN(kTileH, h - top);
        bool changed = false;
        for (int k = 0; k < count && !changed; k++)
            changed = parts[k][0] < left + wide && parts[k][2] > left && parts[k][1] < top + high && parts[k][3] > top;
        if (!changed) continue;
        const id surface = [self freeSurfaceWithWidth:kTileW height:kTileH];
        if (!surface) continue;
        _tiles[(NSUInteger)i].place = i;
        [tiles addObject:_tiles[(NSUInteger)i]];
        [surfaces addObject:surface];
    }
    const int columns = _columns;
    void (^copy)(size_t) = ^(size_t n) {
        const int left = tiles[n].place % columns * kTileW, top = tiles[n].place / columns * kTileH;
        const IOSurfaceRef target = (__bridge IOSurfaceRef)surfaces[n];
        IOSurfaceLock(target, 0, NULL);
        uint8_t *to = IOSurfaceGetBaseAddress(target);
        const size_t step = IOSurfaceGetBytesPerRow(target);
        for (int line = 0; line < MIN(kTileH, h - top); line++)
            memcpy(to + (size_t)line * step, bgra + (size_t)(top + line) * (size_t)stride + (size_t)left * 4,
                   (size_t)MIN(kTileW, w - left) * 4);
        IOSurfaceUnlock(target, 0, NULL);
    };
    // A new page changes most of the window. For a live preview's few tiles other threads are not worth waking
    if (tiles.count >= kManyTiles) dispatch_apply(tiles.count, DISPATCH_APPLY_AUTO, copy);
    else for (size_t n = 0; n < tiles.count; n++) copy(n);
    for (NSUInteger n = 0; n < tiles.count; n++) {
        ETVRTile *tile = tiles[n];
        const CGRect frame = tile.frame;
        bool opaque = true;
        for (ETVRTile *picture in _under) opaque = opaque && !CGRectIntersectsRect(picture.frame, frame);
        if (tile.opaque != opaque) tile.opaque = opaque;
        [self give:tile surface:surfaces[n]];
    }
}

// An animation needs as many again as it changes; the rest, and all of them once nothing moves, is only memory
- (void)trimLater {
    const NSUInteger wanted = (NSUInteger)_changed * 2;
    if (_spare.count > wanted) [_spare removeObjectsInRange:NSMakeRange(0, _spare.count - wanted)];
    _changed = 0;
    if (_trim) {
        _trim.fireDate = [NSDate dateWithTimeIntervalSinceNow:kSpareS];
        return;
    }
    __weak ETVRTiles *weak = self;
    _trim = [NSTimer scheduledTimerWithTimeInterval:kSpareS repeats:NO block:^(NSTimer *timer) {
        (void)timer;
        ETVRTiles *tiles = weak;
        if (!tiles) return;
        tiles->_trim = nil;
        [tiles->_spare removeAllObjects];
    }];
}
@end

static ETVRTiles *tiles_of(cui_app *app, int w, int h) {
    NSWindow *window = (__bridge NSWindow *)cui_app_native_window(app);
    NSView *view = window.contentView;
    if (!view.wantsLayer) view.wantsLayer = YES;
    ETVRTiles *tiles = nil;
    for (CALayer *layer in view.layer.sublayers)
        if ([layer isKindOfClass:ETVRTiles.class]) tiles = (ETVRTiles *)layer;
    if (!tiles) {
        tiles = [ETVRTiles layer];
        tiles.geometryFlipped = !view.layer.contentsAreFlipped;
        view.layer.masksToBounds = YES;  // the last tiles are larger than the window
        [view.layer addSublayer:tiles];
    }
    const CGFloat scale = window.backingScaleFactor;
    tiles.frame = CGRectMake(0, 0, w / scale, h / scale);
    [tiles fitWidth:w height:h scale:scale];
    return tiles;
}

static void show(cui_app *app, const void *bgra, int w, int h, int stride, const int (*parts)[4], int count) {
    const cui__sw_under *under;
    const int live = cui__sw_last_under(app->sw, &under);
    @autoreleasepool {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        ETVRTiles *tiles = tiles_of(app, w, h);
        [tiles showUnder:under count:live scale:tiles.contentsScale];
        [tiles showPixels:bgra width:w height:h stride:stride parts:parts count:count];
        [tiles trimLater];
        [CATransaction commit];
    }
    cui__sw_set_under(app->sw, true);
}

bool cui__plat_present_part(cui_app *app, const void *bgra, int w, int h, int stride, int x, int y, int pw, int ph) {
    const int (*parts)[4], all[1][4] = { { x, y, x + pw, y + ph } };
    const int count = cui__sw_last_parts(app->sw, &parts);
    show(app, bgra, w, h, stride, count < 0 ? all : parts, count < 0 ? 1 : count);
    return true;
}

void cui__plat_present(cui_app *app, const void *bgra, int w, int h, int stride) {
    const int all[1][4] = { { 0, 0, w, h } };
    show(app, bgra, w, h, stride, all, 1);
}

uint8_t *cui__sw_new_pixels(int w, int h) {
    void *pixels = mmap(NULL, (size_t)w * (size_t)h * 4, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    return pixels == MAP_FAILED ? NULL : pixels;
}

void cui__sw_free_pixels(uint8_t *pixels, int w, int h) {
    if (pixels) munmap(pixels, (size_t)w * (size_t)h * 4);
}
