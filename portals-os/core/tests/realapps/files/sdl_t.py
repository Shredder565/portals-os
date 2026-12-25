import sys, os
os.environ['SDL_AUDIODRIVER'] = 'dummy'
def say(*a): print(*a); sys.stdout.flush()
import pygame
from pygame import _sdl2 as sdl2
say('pygame', pygame.version.ver, 'SDL', pygame.get_sdl_version())
say('init', pygame.init())
say('driver', pygame.display.get_driver(), pygame.display.get_desktop_sizes())
s = pygame.display.set_mode((640, 480), pygame.RESIZABLE); pygame.display.set_caption('SDL on Portals')
f = pygame.font.Font(None, 36); clock = pygame.time.Clock(); x, n, keys, color = 0, 0, '', (30, 30, 80)
def draw():
    s.fill(color); pygame.draw.circle(s, (255, 165, 0), (100 + x % 440, 120), 50); pygame.draw.rect(s, (0, 200, 0), (60, 240, 120, 80)); pygame.draw.aaline(s, (255, 255, 255), (200, 240), (400, 330))
    s.blit(f.render('typed: ' + keys, True, (255, 255, 0)), (40, 400)); pygame.display.flip()
run = True; t0 = pygame.time.get_ticks()
while run:
    for e in pygame.event.get():
        if e.type == pygame.QUIT: say('quit'); run = False
        elif e.type == pygame.KEYDOWN: keys += e.unicode; say('key', pygame.key.name(e.key), repr(e.unicode)); run = run and e.key != pygame.K_ESCAPE
        elif e.type == pygame.MOUSEBUTTONDOWN: say('click', e.pos, e.button); color = (90, 20, 20)
        elif e.type == pygame.VIDEORESIZE: say('resize', e.w, e.h)
        elif e.type == pygame.MOUSEWHEEL: say('wheel', e.y)
    draw(); x += 4; n += 1; clock.tick(30)
    if n == 40: say('sdl ready, frames', n, 'ms', pygame.time.get_ticks() - t0, 'at', s.get_at((70, 250))[:3])
    if keys.endswith('f'): keys += '.'; pygame.display.toggle_fullscreen(); say('fullscreen', s.get_size(), bool(pygame.display.is_fullscreen()))
pygame.quit(); say('bye')
