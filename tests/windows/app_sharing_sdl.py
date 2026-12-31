"""可选的 SDL 游戏验收程序：只使用公开的 pygame 输入接口，不依赖 TailRemote。"""
import ctypes
import os
os.environ['PYGAME_HIDE_SUPPORT_PROMPT'] = '1'
import pygame


def play():
    # 不切换本地前台，保持与普通窗口相同的后台运行条件。
    pygame.display.init()
    pygame.display.set_caption('TailRemote · SDL')
    surface = pygame.display.set_mode((640, 360), pygame.NOFRAME | pygame.HIDDEN)
    window = pygame.display.get_wm_info()['window']
    ctypes.windll.user32.ShowWindow(window, 4)
    clock = pygame.time.Clock()
    player = pygame.Rect(36, 282, 42, 12)
    ball = pygame.Rect(70, 115, 14, 14)
    dx, dy = 3, 3
    print(f'ready {window}', flush=True)
    while True:
        for event in pygame.event.get():
            if event.type == pygame.QUIT:
                return
            if event.type in (pygame.KEYDOWN, pygame.KEYUP) and event.key == pygame.K_d:
                print('start' if event.type == pygame.KEYDOWN else 'stop', player.x, flush=True)
        # 通过 SDL 的真实按键状态推进球拍；收到单个按键消息并不能使测试通过。
        pressed = pygame.key.get_pressed()
        player.x = max(0, min(598, player.x + 5 * (pressed[pygame.K_d] - pressed[pygame.K_a])))
        ball.move_ip(dx, dy)
        if ball.right >= 640 or ball.left <= 0:
            dx = -dx
        if ball.top <= 0 or (dy > 0 and player.colliderect(ball)):
            dy = -dy
        if ball.top > 360:
            ball.topleft = (90, 60)
        surface.fill((52, 31, 95))
        pygame.draw.ellipse(surface, (255, 214, 82), ball)
        pygame.draw.rect(surface, (117, 238, 220), player)
        pygame.display.flip()
        clock.tick(60)


if __name__ == '__main__':
    try:
        play()
    finally:
        pygame.quit()
