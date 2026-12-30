"""Isolated server tests, launched by test_avoid_freeze.py --server in Xvfb."""
import os
from bisect import bisect_right
from collections import deque
from pathlib import Path
import queue
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import zlib


def read_history(path, with_position_ticks=False, command_events=None):
    """Decode positions and accepted inputs from the server's TeeHistorian v2 file."""
    data = path.read_bytes()
    pos = data.index(b'\0', 16) + 1

    def integer():
        nonlocal pos
        first = byte = data[pos]
        pos += 1
        n, shift = first & 63, 6
        while byte & 128:
            byte = data[pos]
            pos += 1
            n |= (byte & 127) << shift
            shift += 7
        return ~n if first & 64 else n

    def string():
        nonlocal pos
        end = data.index(b'\0', pos)
        value = data[pos:end].decode('utf-8', errors='replace')
        pos = end + 1
        return value

    positions, inputs, input_ticks, position_ticks = {}, {}, {}, {}
    tick, last_player = 0, -1
    while True:
        kind = integer()
        if kind == -1:
            result = positions, inputs, input_ticks
            return (*result, position_ticks) if with_position_ticks else result
        if kind >= 0 or kind in (-3, -4):
            client = kind if kind >= 0 else integer()
            if client <= last_player:
                tick += 1
            last_player = client
            if kind != -4:
                x, y = positions[client][-1] if kind >= 0 else (0, 0)
                positions.setdefault(client, []).append((x + integer(), y + integer()))
                position_ticks.setdefault(client, []).append(tick)
        elif kind == -2:
            tick += integer() + 1
            last_player = -1
        elif kind == -8:
            integer()
        elif kind in (-5, -6):
            client = integer()
            stream = inputs.setdefault(client, [])
            input_ticks.setdefault(client, []).append(tick)
            prev = stream[-1] if kind == -5 and stream else [0] * 10
            stream.append([x + integer() for x in prev])
        elif kind in (-7, -11):
            if kind == -7:
                integer()
            else:
                pos += 16
            size = integer()
            pos += size
        elif kind == -9:
            integer()
            string()
        elif kind == -10:
            client, flags, name = integer(), integer(), string()
            arguments = [string() for _ in range(integer())]
            if command_events is not None:
                command_events.append((tick, client, flags, name, arguments))
        else:
            raise ValueError(f'Unexpected TeeHistorian event {kind} at {pos}')


def command(fifo, text):
    fd = os.open(fifo, os.O_NONBLOCK | os.O_WRONLY)
    try:
        os.write(fd, (text + '\n').encode())
    finally:
        os.close(fd)


def shotgun_pull_distance(shot_tick, aim_x, positions, ticks):
    """Measure the initial horizontal pull before a later shot or hammer hit."""
    start = bisect_right(ticks, shot_tick - 1) - 1
    end = bisect_right(ticks, shot_tick + 8)
    assert start >= 0 and end > start, (shot_tick, ticks[:1])
    toward_shooter = 1 if aim_x < 0 else -1
    return max(toward_shooter * (x - positions[start][0]) for x, _ in positions[start:end])


def check_attack_phase(events, input_ticks, inputs, first_remote):
    """Require a real idle window and no premature presses in server tick time."""
    marks = {}
    for tick, _, _, name, arguments in events:
        if name == 'echo' and len(arguments) == 1 and arguments[0].startswith('spec-test:'):
            label = arguments[0].removeprefix('spec-test:')
            assert label not in marks, ('duplicate phase marker', label)
            marks[label] = tick
    assert {'idle', 'enable', 'disable'} <= marks.keys(), marks
    idle, enable, disable = (marks[key] for key in ['idle', 'enable', 'disable'])
    assert idle <= enable - 35 < disable and first_remote <= enable, (marks, first_remote)
    # Include the held state at the beginning, not just new input edges.
    begin = max(0, bisect_right(input_ticks, max(idle, first_remote)) - 1)
    assert not any(state[4] & 1 for tick, state in zip(input_ticks[begin:], inputs[begin:])
                   if tick < enable), ('attack before enabling', marks)
    hits = [(tick, state[1:3]) for tick, state in zip(input_ticks, inputs) if state[4] & 1]
    assert hits and all(enable <= tick <= disable + 3 for tick, _ in hits), (marks, hits)
    return marks, hits


def start(args, cwd, env):
    proc = subprocess.Popen(['stdbuf', '-oL', '-eL', *args], cwd=cwd, env=env,
                            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, errors='replace')
    events = queue.Queue()
    recent = deque(maxlen=14)
    log_path = None
    if env.get('SPEC_SERVER_LOGS'):
        directory = Path(env['SPEC_SERVER_LOGS'])
        directory.mkdir(parents=True, exist_ok=True)
        case = env.get('SPEC_SERVER_CASE', 'client')
        log_path = directory / f'{case}-{Path(args[0]).name}-{proc.pid}.log'

    def read():
        log = log_path.open('x') if log_path else None
        try:
            for line in proc.stdout:
                if log:
                    log.write(line)
                    log.flush()
                recent.append(line.rstrip())
                events.put(line.rstrip())
        finally:
            if log:
                log.close()
            events.put(None)

    def expect(marker):
        # Texture/GPU startup can be slow under software rendering or while
        # the operator's game is running. Do not relax gameplay assertions.
        end = time.monotonic() + (120 if marker == 'I fifo: Opened fifo' else 40)
        log = []
        while time.monotonic() < end:
            try:
                line = events.get(timeout=max(0, end - time.monotonic()))
            except queue.Empty:
                break
            if line is None:
                break
            log.append(line)
            if marker in line:
                return line
        raise RuntimeError(f'Missing {marker}: ' + '\n'.join(log[-12:]))

    threading.Thread(target=read, daemon=True).start()
    return proc, expect, recent


def stop(proc, fifo, text):
    try:
        command(fifo, text)
        proc.wait(timeout=8)
    except (OSError, subprocess.TimeoutExpired):
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def frame_stats(frames, label):
    ms = sorted(int(line.split()[1]) / 1000 for line in frames.read_text().splitlines())
    print(f'{label}/60Hz frames={len(ms)} median={ms[len(ms)//2]:.2f}ms '
          f'p95={ms[int(len(ms)*.95)]:.2f}ms max={ms[-1]:.2f}ms '
          f'over_25ms={sum(t > 25 for t in ms)}', flush=True)


def play(build, root, arena, buffer, benchmark=False, laser=False, practice=False, executable=None):
    helpers = arena.startswith('Helpers')
    active_helpers = arena in ('HelpersActive', 'HelpersWar')
    climb = arena in ('GuardClimb', 'HelpersClimb')
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    home = root / f'{arena}-{buffer}-{benchmark}-{laser}-{practice}'
    profile = home / '.local/share/ddnet'
    profile.mkdir(parents=True)
    (profile / 'maps').symlink_to(root / 'maps')
    server = home / 'server'
    server.mkdir()
    (server / 'teehistorian').mkdir()
    (server / 'maps').symlink_to(root / 'maps')
    (server / 'data').symlink_to(build / 'data')
    (server / 'storage.cfg').write_text('add_path $CURRENTDIR\nadd_path $DATADIR\n')
    sf, cf = home / 'sf', home / 'cf'
    env = dict(os.environ, HOME=str(home), XDG_DATA_HOME=str(home / '.local/share'),
               XDG_CONFIG_HOME=str(home / '.config'), XDG_CACHE_HOME=str(home / '.cache'),
               SDL_VIDEODRIVER='x11', SDL_AUDIODRIVER='dummy', LIBGL_ALWAYS_SOFTWARE='1',
                LP_NUM_THREADS='1', LD_LIBRARY_PATH=str(build))
    env['SPEC_SERVER_CASE'] = f'{arena}-buffer{buffer}-laser{int(laser)}-practice{int(practice)}'
    # Use a bounded software-rendering test setup, including the idle remote.
    # Neither process reads the operator's profile or depends on a GPU vendor.
    runtime = ['gfx_gl_major 3', 'gfx_gl_minor 3', 'gfx_vsync 0',
               'cl_refresh_rate 60', 'cl_refresh_rate_inactive 60', 'cl_menu_map ""',
               'cl_download_skins 0', 'bc_discord_rpc 0', 'bc_show_style_picker 0', 'cl_motd_time 0']
    settings = [*runtime, 'cl_antiping 1', 'cl_prediction_margin 12', 'cl_save_settings 0',
                'cl_auto_demo_record 0', 'cl_auto_race_record 0', 'cl_race_ghost 0',
                'kx_dummy_autoconnect 0', 'kx_dummy_limit 3', 'kx_avoid_freeze 1',
                'kx_af_avoid_teleport 1', 'kx_af_avoid_death 1', 'kx_af_nsif 0',
                'kx_af_player_prediction 0', 'kx_af_check_ticks 20', 'kx_af_kick_ticks 11',
                'kx_af_fov 360', 'kx_af_silent 1', 'kx_af_aim_assist 0', 'kx_aimbot 1',
                'kx_aled_enabled 1', 'kx_aled_trigger_ticks 2', 'kx_aled_use_dummies 1',
                'kx_auto_fire 1', f'kx_network_buffer {buffer}', 'bind d +right',
                'bind space +jump', 'bind mouse1 +fire', 'bind a +left', 'bind h +hook']
    if arena == 'Hook':
        settings += ['kx_ab_tee_hook_enabled 1', 'kx_ab_tee_hook_radius 362',
                     'kx_ab_tee_hook_fov 48', 'kx_ab_tee_hook_use_angle 1',
                     'kx_ab_tile_hook_enabled 1', 'kx_ab_tile_hook_fov 24',
                      'kx_ab_tile_hook_radius 362', 'cl_dyncam 0', 'cl_mouse_max_distance 400']
    if arena == 'Fire':
        settings += ['kx_ab_pistol_enabled 1', 'kx_ab_pistol_radius 300', 'kx_ab_pistol_fov 120',
                     'kx_ab_pistol_aim_mode 0', 'kx_ab_pistol_silent 1', 'kx_auto_fire_delay 2',
                      'cl_dyncam 0', 'cl_mouse_max_distance 400', 'bind 2 +weapon2']
    if helpers or arena in ('Guard', 'GuardIDs', 'GuardIdle', 'GuardNearby', 'GuardWall', 'GuardClimb'):
        settings += ['kx_avoid_freeze 0', 'kx_aimbot 0', 'kx_auto_fire 0', 'kx_aled_use_dummies 0',
                     'kx_aled_trigger_ticks 4', 'kx_guard 1', 'kx_main_stand_dist 80',
                      'cl_predict 1', 'cl_predict_dummy 1', 'cl_dummy_copy_moves 0']
    if helpers:
        settings += ['kx_guard 0', 'kx_aled_enabled 0', 'kx_helpers 0', 'kx_target_all 1',
                     'kx_auto_main 1', 'kx_rescue 0', 'kx_target_dist 500', 'kx_fire_dist 63']
    if arena == 'HelpersEdge':
        # The guard must work with an empty target list and must not let
        # All Rescue undo the hit as soon as the opponent touches ice.
        crc = zlib.crc32((root / 'maps/HelpersEdge.map').read_bytes())
        settings += ['kx_target_all 0', 'kx_rescue 1', 'kx_rescue_all 1', 'kx_block_radius 6',
                     f'kx_block_point {crc if crc < 2**31 else crc - 2**32} 3 688 753', 'kx_block_zone 3']
    if active_helpers:
        # This arena's two spawns are 544 pixels apart. The active player
        # does not get the dummy's initial walk; its target must be in range.
        settings += ['kx_helpers_active 1', 'kx_target_dist 800']
    if arena == 'HelpersWar':
        # Marking a former ally as a foe must work without All Target and
        # must not let either rescue switch thaw the opponent after a throw.
        settings += ['kx_target_all 0', 'kx_rescue 1', 'kx_rescue_all 1',
                     'kx_rescue_ids 1', 'kx_bots 1', 'add_friend Other ""', 'add_foe Other ""']
    if arena == 'HelpersTeam':
        crc = zlib.crc32((root / 'maps/HelpersTeam.map').read_bytes())
        settings += ['kx_helpers_team_rescue 1', 'kx_bots 2', 'kx_rescue 0', 'kx_rescue_all 0',
                     f'kx_block_point {crc if crc < 2**31 else crc - 2**32} 3 720 753', 'kx_block_zone 3']
    if arena == 'HelpersWeapons':
        settings += ['kx_helpers_weapons 1', 'kx_target_dist 800', 'kx_bot_kill_on_freeze 0']
    if arena == 'GuardIDs':
        settings += ['kx_target_dist 450', 'kx_guard 2', 'kx_targets 9']
    if arena in ('GuardNearby', 'GuardClimb'):
        # Simulate a saved Helpers main ID that is now the opponent's ID.
        settings += ['kx_main 2', 'kx_auto_main 1', 'kx_helpers 0', 'kx_aled_trigger_ticks 30']
        (profile / 'kx_block.cfg').write_bytes(Path(__file__).with_name('kx_block.cfg').read_bytes())
    if arena == 'GuardWall':
        settings.append('bind g +kx_guard_hit')
    if arena in ('GuardIdle', 'GuardClimb'):
        settings += ['kx_guard 0']
    if arena == 'Laser':
        settings += ['kx_avoid_freeze 0', 'cl_autoswitch_weapons 0',
                     f'kx_laser_unfreeze {int(laser)}', 'kx_laser_unfreeze_auto 1',
                     'kx_laser_unfreeze_angles 64', 'kx_laser_unfreeze_fov 360',
                     'kx_laser_unfreeze_ticks 20', 'kx_laser_unfreeze_cur_dir_ticks 22',
                     'kx_laser_unfreeze_silent 1', 'kx_laser_unfreeze_show_attempt 1',
                     'kx_laser_unfreeze_most_bounces 1']
    # Some per-weapon settings are read only on the first render tick.
    (profile / 'settings_ddnet.cfg').write_text('\n'.join(settings) + '\n')
    settings.append(f'connect 127.0.0.1:{port}')
    (profile / 'test.cfg').write_text('\n'.join(settings) + '\n')
    sv, sv_expect, server_log = start([build / 'DDNet-Server', 'bindaddr 127.0.0.1', 'sv_register 0',
                           f'sv_port {port}', f'sv_map {arena}', 'sv_tee_historian 1',
                           f'sv_input_fifo {sf}'], server, env)
    try:
        sv_expect('I server: Loaded ')
        if arena == 'Drop':
            # Hold the spawn until the client is sending predicted input. The
            # initial fall is shorter than the variable connection warm-up.
            command(sf, 'tune gravity 0')
            sv_expect('gravity changed to 0.00')
        client, expect, client_log = start([executable or build / 'DDNet', *runtime, 'gfx_backend opengl', 'gfx_fullscreen 0',
                                'gfx_screen_width 480', 'gfx_screen_height 320', 'gfx_refresh_rate 60',
                                'snd_enable 0', 'cl_show_welcome 0', 'player_name Probe',
                                f'cl_input_fifo {cf}'], build, env)
        try:
            expect('I fifo: Opened fifo')
            command(cf, 'exec test.cfg')
            sv_expect('player has entered the game. ClientId=0')
            # Initial snapshots, focus and input are asynchronous with server
            # join. Start timed actions after the client has rendered online.
            def wait_online(proc, fifo, reader, name):
                reader(f"'{name}' entered and joined the game")
                win = subprocess.check_output(['xdotool', 'search', '--all', '--onlyvisible', '--pid', str(proc.pid),
                                               '--name', 'spec client'], text=True).splitlines()[0]
                subprocess.run(['xdotool', 'windowfocus', '--sync', win], check=True, timeout=10)
                for _ in range(2):
                    command(fifo, 'screenshot')
                    reader('Saved screenshot to ')

            wait_online(client, cf, expect, 'Probe')
            def practice_state(slot):
                command(cf, 'fast_practice_status')
                line = expect('fast_practice: active=')
                state = dict((key, int(value)) for key, value in re.findall(r'(\w+)=(-?\d+)', line))
                assert state['id'] == slot and state['active'] == 1, line
                return state
            if arena == 'Drop':
                time.sleep(1.0)
                command(sf, 'tune gravity 0.5')
                sv_expect('gravity changed to 0.50')
                time.sleep(2.5)
            elif arena == 'Hook':
                command(sf, 'tune hook_drag_accel 0')
                time.sleep(0.65)
                subprocess.run(['xdotool', 'mousemove_relative', '--', '300', '0'], check=True)
                time.sleep(0.2)
                if benchmark:
                    frames = home / 'frames.txt'
                    command(cf, f'benchmark_quit 5 {frames}')
                # Keep the starting position fixed for repeated edge presses.
                for _ in range(12 if benchmark else 4):
                    subprocess.run(['xdotool', 'keydown', 'h'], check=True)
                    time.sleep(0.16)
                    subprocess.run(['xdotool', 'keyup', 'h'], check=True)
                    time.sleep(0.16)
                if benchmark:
                    client.wait(timeout=20)
                    frame_stats(frames, 'hook')
                else:
                    # With the default tuning, actually pull the tee to the block.
                    command(sf, 'tune hook_drag_accel 3')
                    time.sleep(0.35)
                    subprocess.run(['xdotool', 'keydown', 'h'], check=True)
                    time.sleep(0.43)
                    subprocess.run(['xdotool', 'keyup', 'h'], check=True)
                    time.sleep(0.35)
            elif arena == 'GuardWall':
                time.sleep(0.55)
                # Walk off the shelf then back into the one-tile-high gap.
                subprocess.run(['xdotool', 'keydown', 'd'], check=True)
                time.sleep(0.68)
                subprocess.run(['xdotool', 'keyup', 'd'], check=True)
                time.sleep(0.5)
                subprocess.run(['xdotool', 'keydown', 'a'], check=True)
                time.sleep(1.15)
                subprocess.run(['xdotool', 'keyup', 'a'], check=True)
                command(cf, 'dummy_connect 1')
                sv_expect('player has entered the game. ClientId=1')
                time.sleep(1.1)
                subprocess.run(['xdotool', 'keydown', 'g'], check=True)
                for _ in range(4):
                    subprocess.run(['xdotool', 'keydown', 'space'], check=True)
                    time.sleep(0.16)
                    subprocess.run(['xdotool', 'keyup', 'space'], check=True)
                    time.sleep(0.3)
                subprocess.run(['xdotool', 'keyup', 'g'], check=True)
                time.sleep(0.4)
                command(cf, 'kx_guard')
                print(expect('kx_guard: mode=1 slot=1 actor=1'), flush=True)
            elif arena == 'HelpersFall':
                # A normal double jump can reach the objective's height and
                # correctly cancel the fall timer. Force a stranded landing.
                command(sf, 'tune ground_jump_impulse 0')
                command(sf, 'tune air_jump_impulse 0')
                command(sf, 'tune hook_drag_accel 0')
                time.sleep(0.65)
                command(cf, 'kx_block_zone 2')
                expect('kx_block_zone: Spawn')
                command(cf, 'kx_block_mark')
                command(cf, 'kx_bot_kill_on_freeze 0')
                command(cf, 'kx_block_fall_kill 1')
                command(cf, 'kx_helpers 1')
                command(cf, 'dummy_connect 1')
                sv_expect('player has entered the game. ClientId=1')
                time.sleep(4.5)
                command(cf, 'kx_helpers 0')
            elif arena in ('HelpersZone', 'HelpersCross'):
                time.sleep(0.65)
                command(cf, 'kx_block_zone 2')
                expect('kx_block_zone: Spawn')
                command(cf, 'kx_block_radius 18')
                expect('kx_block_radius: 18 tiles')
                command(cf, 'kx_block_mark')
                command(cf, 'kx_block_zone 3')
                expect('kx_block_zone: Right WB')
                subprocess.run(['xdotool', 'keydown', 'a'], check=True)
                time.sleep(0.32)
                subprocess.run(['xdotool', 'keyup', 'a'], check=True)
                command(cf, 'dummy_connect 1')
                sv_expect('player has entered the game. ClientId=1')
                time.sleep(1.1)
                command(cf, 'kx_bot_spawn_side 1')
                command(cf, 'kx_aled_enabled 1')
                command(cf, 'kx_guard 3')
                command(cf, 'kx_helpers 1')
                time.sleep(5.0 if arena == 'HelpersCross' else 1.8)
                command(cf, 'kx_block_zone 2')
                expect('kx_block_zone: Spawn')
                time.sleep(5.0 if arena == 'HelpersCross' else 1.8)
                command(cf, 'kx_guard 0')
                command(cf, 'kx_helpers 0')
                command(cf, 'kx_block_fall_kill 0')
                command(cf, 'cl_save_settings 1')
                time.sleep(0.3)
            elif helpers or arena in ('GuardIDs', 'GuardNearby', 'GuardClimb'):
                if climb:
                    # Only map anchors work. Vertical motion of the remote tee
                    # now requires a real hammer hit, even if the guard overshoots.
                    command(sf, 'tune player_hooking 0')
                time.sleep(0.55)
                if arena == 'HelpersWeapons':
                    command(sf, 'tune player_hooking 0')
                    subprocess.run(['xdotool', 'keydown', 'a'], check=True)
                    time.sleep(0.6)
                    subprocess.run(['xdotool', 'keyup', 'a'], check=True)
                if not climb and arena not in ('HelpersPull', 'HelpersEdge', 'HelpersActive', 'HelpersWar', 'HelpersTeam', 'HelpersWeapons'):
                    subprocess.run(['xdotool', 'keydown', 'd'], check=True)
                    time.sleep(0.62)
                    subprocess.run(['xdotool', 'keyup', 'd'], check=True)
                if not active_helpers:
                    command(cf, 'dummy_connect 1')
                    sv_expect('player has entered the game. ClientId=1')
                if arena == 'HelpersEdge':
                    command(cf, 'kx_block_guard')
                    expect('kx_block_guard: on')
                    command(cf, 'kx_helpers 1')
                time.sleep(1.25)
                if arena == 'HelpersEdge':
                    command(cf, 'kx_helpers 0')
                # A separate idle test client is a remote ID, unlike our own
                # connected slots which must never be selected as opponents.
                other = home / 'other'
                (other / '.local/share/ddnet').mkdir(parents=True)
                (other / '.local/share/ddnet/maps').symlink_to(root / 'maps')
                (other / '.local/share/ddnet/settings_ddnet.cfg').write_text(
                    '\n'.join([*runtime, 'cl_save_settings 0', 'cl_auto_demo_record 0',
                               'cl_auto_race_record 0', 'cl_race_ghost 0']) + '\n')
                other_env = dict(env, HOME=str(other), XDG_DATA_HOME=str(other / '.local/share'),
                                 XDG_CONFIG_HOME=str(other / '.config'), XDG_CACHE_HOME=str(other / '.cache'))
                of = other / 'fifo'
                remote, join, _ = start([executable or build / 'DDNet', *runtime, 'gfx_backend opengl', 'gfx_fullscreen 0',
                                         'gfx_screen_width 480', 'gfx_screen_height 320', 'gfx_refresh_rate 50',
                                         'snd_enable 0', 'cl_show_welcome 0', 'player_name Other', 'cl_save_settings 0',
                                         f'cl_input_fifo {of}'], build, other_env)
                try:
                    join('I fifo: Opened fifo')
                    command(of, f'connect 127.0.0.1:{port}')
                    sv_expect(f'player has entered the game. ClientId={1 if active_helpers else 2}')
                    wait_online(remote, of, join, 'Other')
                    if not helpers:
                        command(sf, 'echo spec-test:idle')
                        sv_expect('spec-test:idle')
                    # The remote starts sending inputs after loading the first
                    # snapshots. Leave a full idle window before enabling Helpers.
                    time.sleep(1.65 if helpers else 0.85)
                    if not helpers:
                        command(sf, 'echo spec-test:enable')
                        sv_expect('spec-test:enable')
                    if arena == 'HelpersTeam':
                        # Move the allied remote onto/through the ordinary strip.
                        command(of, 'bind right "+right; echo spec-team-moving"')
                        join('bound right = +right')
                        subprocess.run(['xdotool', 'keydown', 'Right'], check=True)
                        try:
                            join('spec-team-moving')
                            time.sleep(0.36)
                        finally:
                            subprocess.run(['xdotool', 'keyup', 'Right'], check=True)
                    if helpers:
                        command(cf, 'kx_helpers 1')
                    elif arena == 'GuardIDs':
                        command(cf, 'kx_targets 2')
                    else:
                        command(cf, 'exec kx_block.cfg')
                        expect('kx_guard: mode=3 slot=1 actor=1')
                    time.sleep(2.9 if climb else 5.2 if arena == 'HelpersCeiling' or active_helpers else 3.0 if arena in ('HelpersTeam', 'HelpersWeapons') else 1.45)
                    if not helpers and arena != 'GuardIDs':
                        command(cf, 'kx_guard')
                        status = expect('kx_guard: mode=3 slot=1 actor=1')
                        print(status, flush=True)
                        assert 'last_press=-1' not in status, status
                    if not helpers:
                        command(sf, 'echo spec-test:disable')
                        sv_expect('spec-test:disable')
                    command(cf, 'kx_helpers 0' if helpers else 'kx_guard 0')
                    if active_helpers:
                        command(cf, 'kx_helpers_active 0')
                    time.sleep(0.35)
                finally:
                    stop(remote, of, 'quit')
            elif arena in ('Guard', 'GuardIdle'):
                time.sleep(0.55)
                subprocess.run(['xdotool', 'keydown', 'd'], check=True)
                time.sleep(0.68)
                subprocess.run(['xdotool', 'keyup', 'd'], check=True)
                command(cf, 'dummy_connect 1')
                sv_expect('player has entered the game. ClientId=1')
                time.sleep(1.25)
                if benchmark:
                    frames = home / 'frames.txt'
                    command(cf, f'benchmark_quit 5 {frames}')
                # Cross a one-tile freeze strip, then release movement so the
                # secondary tee can pull the main back and hammer it free.
                subprocess.run(['xdotool', 'keydown', 'd'], check=True)
                time.sleep(0.65)
                subprocess.run(['xdotool', 'keyup', 'd'], check=True)
                # Keep the observation shorter than natural thaw (150 ticks),
                # with time for a hook timeout and a second cast.
                time.sleep(2.2)
                command(cf, 'kx_guard 0')
                time.sleep(0.38)
                if benchmark:
                    client.wait(timeout=20)
                    frame_stats(frames, arena.lower())
            elif arena == 'Fire':
                # Leave spawn for the stationary target and aim back towards it.
                time.sleep(0.55)
                subprocess.run(['xdotool', 'key', '2', 'keydown', 'd'], check=True)
                time.sleep(0.42)
                subprocess.run(['xdotool', 'keyup', 'd'], check=True)
                command(cf, 'dummy_connect 1')
                sv_expect('player has entered the game. ClientId=1')
                time.sleep(0.65)
                subprocess.run(['xdotool', 'mousemove_relative', '--', '-700', '-120'], check=True)
                time.sleep(0.25)
                if benchmark:
                    frames = home / 'frames.txt'
                    command(cf, f'benchmark_quit 5 {frames}')
                for _ in range(10 if benchmark else 4):
                    subprocess.run(['xdotool', 'mousedown', '1'], check=True)
                    time.sleep(0.24)
                    subprocess.run(['xdotool', 'mouseup', '1'], check=True)
                    time.sleep(0.16)
                if benchmark:
                    client.wait(timeout=20)
                    frame_stats(frames, 'fire')
                else:
                    time.sleep(0.5)
                    subprocess.run(['xdotool', 'keydown', 'a'], check=True)
                    time.sleep(0.15)
                    subprocess.run(['xdotool', 'keyup', 'a'], check=True)
                    time.sleep(0.35)
            elif arena == 'Laser':
                time.sleep(0.55)
                subprocess.run(['xdotool', 'keydown', 'd'], check=True)
                time.sleep(1.85)
                subprocess.run(['xdotool', 'keyup', 'd', 'keydown', 'space'], check=True)
                time.sleep(0.16)
                subprocess.run(['xdotool', 'keyup', 'space'], check=True)
                time.sleep(0.45)
            elif arena == 'Wall':
                time.sleep(0.35)
                subprocess.run(['xdotool', 'keydown', 'd'], check=True)
                if benchmark:
                    time.sleep(1.7)
                    frames = home / 'frames.txt'
                    command(cf, f'benchmark_quit 5 {frames}')
                    client.wait(timeout=20)
                    frame_stats(frames, 'wall')
                else:
                    time.sleep(2.2)
                subprocess.run(['xdotool', 'keyup', 'd'], check=True)
                time.sleep(0.35)
                if buffer:
                    command(cf, 'bc_inputs 6; bc_cloud_input_amount 100; kx_show_trajectory 1')
                    for slot in [1, 2]:
                        command(cf, f'dummy_connect {slot}')
                        sv_expect(f'player has entered the game. ClientId={slot}')
                        time.sleep(0.6)
                    if practice:
                        command(cf, 'cl_dummy 2')
                        time.sleep(0.45)
                        command(cf, 'fast_practice_toggle')
                        time.sleep(0.3)
                        for slot in [2, 0, 1, 2]:
                            command(cf, f'cl_dummy {slot}')
                            time.sleep(0.33)
                            before = practice_state(slot if slot != 1 else -1)
                            subprocess.run(['xdotool', 'keydown', 'a', 'mousedown', '1'], check=True)
                            time.sleep(0.25)
                            subprocess.run(['xdotool', 'keyup', 'a', 'mouseup', '1'], check=True)
                            time.sleep(0.25)
                            after = practice_state(slot if slot != 1 else -1)
                            print(f'practice slot={slot} x={before["x"]}->{after["x"]} '
                                  f'ticks={after["tick"] - before["tick"]}', flush=True)
                            if slot != 1:
                                assert after['partner'] == 2 - slot and after['tick'] > before['tick'], (before, after)
                                assert after['x'] < before['x'] - 10, (before, after)
                        command(cf, 'kill')
                        time.sleep(0.28)
                        reset = practice_state(2)
                        assert reset['x'] > after['x'] + 10, (after, reset)
                        print(f'practice kill reset x={after["x"]}->{reset["x"]}', flush=True)
                        command(cf, 'fast_practice_toggle')
                        time.sleep(0.4)
                    for slot in [2, 1, 0]:
                        command(cf, f'cl_dummy {slot}')
                        time.sleep(0.4)
                        if slot:
                            subprocess.run(['xdotool', 'keydown', 'd'], check=True)
                            time.sleep(0.28)
                            subprocess.run(['xdotool', 'keyup', 'd'], check=True)
                            time.sleep(0.25)
                    if practice:
                        command(cf, 'cl_dummy 2')
                        time.sleep(0.38)
                        command(cf, 'fast_practice_toggle')
                        time.sleep(0.35)
                        command(cf, 'cl_dummy 0')
                        time.sleep(0.38)
                        command(cf, 'dummy_disconnect 2')
                        time.sleep(0.55)
                        command(cf, 'fast_practice_status')
                        expect('fast_practice: active=0')
                        # Losing a participant must return input to the server.
                        subprocess.run(['xdotool', 'keydown', 'space'], check=True)
                        time.sleep(0.18)
                        subprocess.run(['xdotool', 'keyup', 'space'], check=True)
                        time.sleep(0.35)
            else:
                time.sleep(2.5)
        finally:
            stop(client, cf, 'quit')
    finally:
        stop(sv, sf, 'shutdown')
    history, = (server / 'teehistorian').glob('*.teehistorian')
    commands = []
    positions, inputs, input_ticks, position_ticks = read_history(history, with_position_ticks=True, command_events=commands)
    furthest = max(x for x, _ in positions[0])
    actions = [(s[0], s[3], s[5]) for s in inputs[0]]
    print(f'{arena} buffer={buffer}: max_x={furthest} players={len(positions)} '
          f'jump={any(a[1] for a in actions)} final={actions[-1]}', flush=True)
    if client.returncode or sv.returncode:
        raise RuntimeError(f'client={client.returncode}, server={sv.returncode}\n' +
                            '\n'.join(client_log if client.returncode else server_log))
    if arena == 'GuardWall':
        assert len(positions) == 2
        hits = [s[1:3] for s in inputs[1] if s[4] & 1]
        print(f'platform: lower={positions[0][-6:]} upper={positions[1][-3:]} hits={hits}', flush=True)
        assert any(x < 340 and y >= 750 for x, y in positions[0]) and max(y for _, y in positions[1]) < 704
        assert hits and all(abs(x) < 75 and y > 220 for x, y in hits) and not inputs[1][-1][4] & 1
        return
    if arena == 'HelpersFall':
        assert len(positions) == 2
        drops = sum(prev[1] - cur[1] > 220 for prev, cur in zip(positions[1], positions[1][1:]))
        print(f'fall: helper respawns={drops}, main={positions[0][-1]}, '
              f'spawn={positions[1][0]}, lowest={max(y for _, y in positions[1])}', flush=True)
        assert drops >= 1 and all(y < 480 for _, y in positions[0]), positions[1][-8:]
        return
    if arena in ('HelpersZone', 'HelpersCross'):
        assert len(positions) == 2
        edge = max(x for x, _ in positions[1])
        print(f'wayblock: right={edge} return={positions[1][-1]}', flush=True)
        assert 700 <= edge < 896 and abs(positions[1][-1][0] - 336) <= 30, positions[1][-10:]
        assert not any(s[4] & 1 or s[5] for s in inputs[1])
        cfg = (profile / 'settings_ddnet.cfg').read_text().splitlines()
        assert 'kx_block_zone 2' in cfg and 'kx_block_fall_kill 0' in cfg
        assert 'kx_block_radius 18' in cfg and 'kx_helpers_learn 1' in cfg and 'kx_block_guard 1' in cfg
        if arena == 'HelpersCross':
            entries = sum(not (576 <= a[0] < 640) and 576 <= b[0] < 640 for a, b in zip(positions[1], positions[1][1:]))
            print(f'curtain crossings={entries}, furthest={edge}, return={positions[1][-1]}', flush=True)
            assert entries == 2 and sum(s[3] for s in inputs[1]) >= 2
        crc = zlib.crc32((root / f'maps/{arena}.map').read_bytes())
        marks = [tuple(map(int, line.split()[1:])) for line in cfg if line.startswith('kx_block_point ')]
        assert len(marks) == 1 and marks[0][0] % (1 << 32) == crc and marks[0][1:] == (2, 336, 753), marks
        print(f'zone saved: CRC={crc} spawn={marks[0][2:]}', flush=True)
        return
    if active_helpers:
        hits = [(t, s[1:3]) for t, s in zip(input_ticks[0], inputs[0]) if s[4] & 1]
        print(f'spec active main: start={positions[0][0]} end={positions[0][-1]} remote={positions[1][-1]} hits={hits[:3]}', flush=True)
        assert len(positions) == 2 and max(x for x, _ in positions[0]) > 600 and hits
        assert any(x >= 896 for x, _ in positions[1])
        assert not inputs[0][-1][0] and not inputs[0][-1][5] and not (inputs[0][-1][4] & 1)
        if arena == 'HelpersWar':
            assert len(hits) == 1, ('foe was thawed or hit again', hits)
            print('spec war live: attack former ally without All Target; no rescue after throw: pass', flush=True)
        return
    if helpers or arena in ('GuardIDs', 'GuardNearby', 'GuardClimb'):
        assert len(positions) == 3
        guard = inputs[1]
        hits = [(t, s[1:3]) for t, s in zip(input_ticks[1], guard) if s[4] & 1]
        first_remote = input_ticks[2][0]
        if arena == 'HelpersTeam':
            print(f'spec guard rescue: remote={positions[2][0]} to {positions[2][-1]} hits={hits[:3]} '
                  f'rightmost={max(x for x, _ in positions[2])} inputs={len(inputs[2])}', flush=True)
            assert hits and any(s[5] for s in guard)
            assert any(576 <= x < 608 for x, _ in positions[2]) and positions[2][-1][0] >= 608
            assert min(y for _, y in positions[2]) < 730
            assert not guard[-1][5] and not (guard[-1][4] & 1)
            return
        if arena == 'HelpersWeapons':
            shots = [(t, s[1:3]) for t, s in zip(input_ticks[1], guard) if s[4] & 1 and s[7] == 3]
            assert shots and shots[0][1][0] < 0, shots
            assert all(s[0] == 0 and not s[3] and not s[5] for s in inputs[2]), inputs[2][:5]
            tick, (aim_x, _) = shots[0]
            moved = shotgun_pull_distance(tick, aim_x, positions[2], position_ticks[2])
            print(f'spec shotgun server: shots={shots[:3]} remote_pulled={moved}', flush=True)
            # A default grounded DDNet shotgun pull moves an idle tee about 10
            # pixels before friction stops it. Later hits are checked separately.
            assert moved >= 8, (tick, moved)
            # The first pull is horizontal. Helpers can then catch the target
            # and hammer it airborne, so a later valid shotgun shot points up.
            # Check each shot against the actual opponent, not its spawn side.
            for tick, (aim_x, aim_y) in shots:
                actor = positions[1][max(0, bisect_right(position_ticks[1], tick) - 1)]
                target = positions[2][max(0, bisect_right(position_ticks[2], tick) - 1)]
                assert aim_x * (target[0] - actor[0]) + aim_y * (target[1] - actor[1]) > 0, (tick, (aim_x, aim_y), actor, target)
            assert not any(s[5] for s in guard) and not guard[-1][4] & 1
            return
        if arena == 'HelpersEdge':
            end = positions[1][-1]
            print(f'guard edge: remote={positions[2][0]} to {positions[2][-1]} hammer={hits[:4]} return={end}', flush=True)
            assert positions[2][0][0] == 880 and any(x >= 896 for x, _ in positions[2])
            assert len(hits) == 1 and hits[0][0] > first_remote + 35 and hits[0][1][0] > 0
            assert all(x < 896 and y <= 753 for x, y in positions[1]) and abs(end[0] - 688) <= 24
            assert not guard[-1][5] and not (guard[-1][4] & 1)
            return
        if arena == 'HelpersCeiling':
            rises = sum(a[1] >= 704 > b[1] for a, b in zip(positions[2], positions[2][1:]))
            print(f'ceiling throws={rises}, hammer={hits[:6]}, remote min_y={min(y for _, y in positions[2])}', flush=True)
            assert rises >= 2 and len(hits) >= 2 and hits[1][0] - hits[0][0] >= 150
            assert min(y for _, y in positions[1]) >= 704 and not guard[-1][4] & 1 and not guard[-1][5]
            return
        if arena == 'HelpersPull':
            near = min(x for x, _ in positions[1])
            far = max(x for x, _ in positions[2])
            print(f'pull: min helper x={near}, max opponent x={far}, strip=[576,608), hammer={hits}', flush=True)
            assert positions[2][0][0] < 576 and far >= 576 and near >= 608
            assert not hits and any(s[5] and s[1] < 0 for s in guard)
            assert not guard[-1][0] and not guard[-1][5]
            return
        print(f'{arena}: first remote input={first_remote} hammer={hits[:5]} '
              f'remote min_y={min(y for _, y in positions[2])}', flush=True)
        if not helpers:
            marks, hits = check_attack_phase(commands, input_ticks[1], guard, first_remote)
            print(f'{arena}: server phases={marks}; no hammer before enable: pass', flush=True)
        else:
            assert hits and hits[0][0] > first_remote + 35, (hits, guard[-10:])
        if climb:
            crc = zlib.crc32((root / f'maps/{arena}.map').read_bytes())
            routes = (profile / f'Kinetix/Helpers/{crc:08x}.routes').read_bytes()
            print(f'learned routes on climb: {len(routes) // 7} ({arena})', flush=True)
            assert 0 < len(routes) <= 2048 * 7 and len(routes) % 7 == 0
            casts = [(t, s[1:3]) for t, s in zip(input_ticks[1], guard) if s[5] and s[1] < 0 and s[2] < 0]
            print(f'climb: spawn={positions[1][0]} min_y={min(y for _, y in positions[1])} hooks={casts[:3]}', flush=True)
            assert positions[1][0][1] >= 750 and any(t < hits[0][0] for t, _ in casts)
            assert any(x < 576 and y <= 465 for x, y in positions[1]), positions[1][-10:]
            assert min(y for _, y in positions[2]) < 425 and min(y for _, y in positions[0]) >= 460
        else:
            # Native tactics may already have pulled the tee overhead by the
            # first hammer hit. Check its actual location, not its spawn side.
            for tick, (aim_x, aim_y) in hits:
                actor = positions[1][max(0, bisect_right(position_ticks[1], tick) - 1)]
                target = positions[2][max(0, bisect_right(position_ticks[2], tick) - 1)]
                assert aim_x * (target[0] - actor[0]) + aim_y * (target[1] - actor[1]) > 0, (tick, (aim_x, aim_y), actor, target)
            assert min(y for _, y in positions[2]) < 720 and min(y for _, y in positions[0]) >= 750
        assert not guard[-1][0] and not (guard[-1][4] & 1) and not guard[-1][5]
        return
    if arena == 'GuardIdle':
        assert len(positions) == 2 and furthest >= 896
        assert not any(s[0] or s[3] or s[4] & 1 or s[5] for s in inputs[1])
        return
    if arena == 'Guard':
        assert len(positions) == 2
        guard = inputs[1]
        hits = [s[1:3] for s in guard if s[4] & 1]
        hooks = [s[1:3] for s in guard if s[5]]
        edge = max(x for x, _ in positions[1])
        height = min(y for _, y in positions[0])
        print(f'guard max_x={edge} hook={len(hooks)} hammer={hits[:6]} main_y={height} '
              f'end={positions[0][-1]}/{positions[1][-1]}', flush=True)
        assert furthest >= 896 and 710 < edge < 896 and hooks, (positions[0][-6:], guard[-6:])
        assert hits and height < 720 and positions[0][-1][0] < 896, (positions[0][-10:], guard[-10:])
        assert not any(guard[-1][k] for k in (0, 3, 5, 7)) and not (guard[-1][4] & 1), guard[-1]
        assert not any(s[4] & 1 or s[5] for s in inputs[0]), inputs[0][-6:]
        return
    if arena == 'Hook':
        presses = [s[1:3] for i, s in enumerate(inputs[0]) if s[5] and (i == 0 or not inputs[0][i-1][5])]
        print(f'hook presses={len(presses)} aim={presses[:6]}', flush=True)
        if not benchmark:
            assert len(presses) == 5 and all(x > 0 and y < 0 for x, y in presses), inputs[0][-16:]
            assert furthest > 370 and not actions[-1][2], (positions[0][-8:], actions[-10:])
        return
    if arena == 'Fire':
        counters = [s[4] for s in inputs[0]]
        presses = sum((b & 1) and not (a & 1) for a, b in zip(counters, counters[1:]))
        repeats = sum((a & 1) and (b & 1) and a != b for a, b in zip(counters, counters[1:]))
        print(f'fire presses={presses} repeats={repeats} final={counters[-1]}', flush=True)
        assert len(positions) == 2 and 420 < furthest < 635, (furthest, positions[1][-1])
        if not benchmark:
            assert presses == 4 and repeats >= 4 and not (counters[-1] & 1), counters
            after = next(i for i, s in enumerate(inputs[0]) if s[0] == -1)
            assert len(set(counters[after:])) == 1 and actions[-1] == (0, 0, 0), inputs[0][-10:]
            assert not any(s[4] & 1 for s in inputs[1]), inputs[1][-10:]
        return
    if arena == 'Wall' and benchmark:
        assert 800 < furthest < 896, (positions[0][-12:], list(zip(input_ticks[0], actions))[-16:])
    if benchmark:
        return
    if arena == 'Laser':
        changes = []
        for tick, packet in zip(input_ticks[0], inputs[0]):
            if not changes or changes[-1][1] != packet[4]:
                changes.append((tick, packet[4], packet[7], packet[1], packet[2]))
        jumped = any(a[0] > 928 and a[1] >= 930 and b[1] < a[1] for a, b in zip(positions[0], positions[0][1:]))
        print(f'laser={laser} fire(tick,counter,weapon,x,y)={changes[:12]} jump after strip={jumped}', flush=True)
        assert furthest > 928 and any(y >= 930 for x, y in positions[0]), positions[0][-10:]
        assert any(s[3] for s in inputs[0]), 'jump was not requested'
        assert [s[1] for s in changes] == ([0, 1, 2] if laser else [0]), changes[:20]
        if laser:
            assert changes[1][2] == 5 and changes[2][0] - changes[1][0] <= 4, changes
        assert jumped == laser, (changes, positions[0][-10:], inputs[0][-8:])
    elif arena == 'Wall':
        assert 892 <= furthest < 896, (furthest, actions[-15:])
        if buffer:
            if practice:
                assert any(s[3] for s in inputs[0]), 'practice still active after dummy disconnect'
                for slot in [0, 1, 2]:
                    assert not any(s[0] < 0 or s[4] for s in inputs[slot]), (slot, inputs[slot][-12:])
            for slot in [1, 2]:
                assert any(s[0] == 1 for s in inputs[slot]), (slot, inputs[slot][-6:])
                assert inputs[slot][-1][0] == 0, (slot, inputs[slot][-6:])
    else:
        print('drop: first input, fall, jump ticks:', input_ticks[0][0], position_ticks[0][1:2],
              [t for t, packet in zip(input_ticks[0], inputs[0]) if packet[3]], flush=True)
        assert any(a[1] for a in actions), (actions[-15:], positions[0][-5:])
        assert any(b[1] < a[1] for a, b in zip(positions[0], positions[0][1:])), 'No actual upward motion'
    assert actions[-1] == (0, 0, 0), actions[-15:]


if __name__ == '__main__':
    build, fixture = (Path(argument).resolve() for argument in sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix='avoid-sv-') as tmp:
        root = Path(tmp)
        (root / 'maps').mkdir()
        subprocess.run([fixture, '--arenas', root / 'maps/Wall.map', root / 'maps/Drop.map', root / 'maps/Laser.map'], check=True)
        (root / 'maps/Fire.map').symlink_to('Wall.map')
        (root / 'maps/Guard.map').symlink_to('Wall.map')
        (root / 'maps/GuardIdle.map').symlink_to('Wall.map')
        (root / 'maps/GuardIDs.map').symlink_to('Wall.map')
        (root / 'maps/GuardNearby.map').symlink_to('Wall.map')
        (root / 'maps/HelpersZone.map').symlink_to('Wall.map')
        if '--edge' in sys.argv or '--war' in sys.argv or '--helpers' in sys.argv or '--spec' in sys.argv or len(sys.argv) == 3:
            subprocess.run([fixture, '--edge-map', root / 'maps/HelpersEdge.map'], check=True)
            (root / 'maps/HelpersActive.map').symlink_to('HelpersEdge.map')
            (root / 'maps/HelpersWar.map').symlink_to('HelpersEdge.map')
        if '--block' in sys.argv or '--helpers' in sys.argv or len(sys.argv) == 3:
            subprocess.run([fixture, '--block-maps', root / 'maps/HelpersCross.map', root / 'maps/HelpersCeiling.map'], check=True)
        executable = Path(sys.argv[sys.argv.index('--client') + 1]).resolve() if '--client' in sys.argv else None
        if '--hook' in sys.argv or '--frames' in sys.argv or len(sys.argv) == 3:
            subprocess.run([fixture, '--hook-map', root / 'maps/Hook.map'], check=True)
        if '--guard-wall' in sys.argv or len(sys.argv) == 3:
            subprocess.run([fixture, '--guard-map', root / 'maps/GuardWall.map'], check=True)
        if '--guard-climb' in sys.argv or '--helpers' in sys.argv or '--spec' in sys.argv or len(sys.argv) == 3:
            subprocess.run([fixture, '--climb-map', root / 'maps/GuardClimb.map'], check=True)
            (root / 'maps/HelpersClimb.map').symlink_to('GuardClimb.map')
            (root / 'maps/HelpersBlock.map').symlink_to('Wall.map')
            subprocess.run([fixture, '--pull-map', root / 'maps/HelpersPull.map'], check=True)
            (root / 'maps/HelpersTeam.map').symlink_to('HelpersPull.map')
        if '--fall' in sys.argv or '--helpers' in sys.argv or len(sys.argv) == 3:
            subprocess.run([fixture, '--fall-map', root / 'maps/HelpersFall.map'], check=True)
        if '--spec' in sys.argv or len(sys.argv) == 3:
            subprocess.run([fixture, '--weapons-map', root / 'maps/HelpersWeapons.map'], check=True)
        if '--spec' in sys.argv:
            play(build, root, 'HelpersActive', 3, executable=executable)
            play(build, root, 'HelpersWar', 3, executable=executable)
            play(build, root, 'HelpersTeam', 3, executable=executable)
            play(build, root, 'HelpersWeapons', 3, executable=executable)
        elif '--edge' in sys.argv:
            play(build, root, 'HelpersEdge', 3, executable=executable)
        elif '--war' in sys.argv:
            play(build, root, 'HelpersWar', 3, executable=executable)
        elif '--block' in sys.argv:
            play(build, root, 'HelpersCross', 0, executable=executable)
            play(build, root, 'HelpersCeiling', 0, executable=executable)
        elif '--fall' in sys.argv:
            play(build, root, 'HelpersFall', 0, executable=executable)
        elif '--zone' in sys.argv:
            play(build, root, 'HelpersZone', 0, executable=executable)
        elif '--helpers' in sys.argv:
            play(build, root, 'HelpersClimb', 3, executable=executable)
            play(build, root, 'HelpersBlock', 0, executable=executable)
            play(build, root, 'HelpersPull', 0, executable=executable)
            play(build, root, 'HelpersCross', 0, executable=executable)
            play(build, root, 'HelpersCeiling', 0, executable=executable)
            play(build, root, 'HelpersEdge', 3, executable=executable)
            play(build, root, 'HelpersZone', 0, executable=executable)
            play(build, root, 'HelpersFall', 0, executable=executable)
        elif '--guard-climb' in sys.argv:
            play(build, root, 'GuardClimb', 3, executable=executable)
        elif '--guard-wall' in sys.argv:
            play(build, root, 'GuardWall', 0, executable=executable)
        elif '--guard-nearby' in sys.argv:
            play(build, root, 'GuardNearby', 3, executable=executable)
        elif '--guard-ids' in sys.argv:
            play(build, root, 'GuardIDs', 0, executable=executable)
        elif '--guard-control' in sys.argv:
            play(build, root, 'GuardIdle', 0, benchmark=True, executable=executable)
        elif '--guard' in sys.argv:
            play(build, root, 'Guard', 0, benchmark='--frames' in sys.argv, executable=executable)
        elif '--fire' in sys.argv:
            play(build, root, 'Fire', 3, benchmark='--frames' in sys.argv, executable=executable)
        elif '--hook' in sys.argv:
            play(build, root, 'Hook', 3, benchmark='--frames' in sys.argv, executable=executable)
        elif '--wall' in sys.argv:
            play(build, root, 'Wall', 0, benchmark='--frames' in sys.argv, executable=executable)
        elif '--frames' in sys.argv:
            play(build, root, 'Wall', 0, benchmark=True, executable=executable)
            play(build, root, 'Hook', 3, benchmark=True, executable=executable)
            play(build, root, 'Fire', 3, benchmark=True, executable=executable)
        elif '--laser' in sys.argv:
            play(build, root, 'Laser', 3, laser=True, executable=executable)
        elif '--practice' in sys.argv:
            play(build, root, 'Wall', 3, practice=True)
        else:
            play(build, root, 'Wall', 0)
            play(build, root, 'Drop', 3)
            play(build, root, 'Hook', 3)
            play(build, root, 'Fire', 3)
            play(build, root, 'Guard', 0)
            play(build, root, 'GuardIDs', 0)
            play(build, root, 'GuardNearby', 3)
            play(build, root, 'GuardClimb', 3)
            play(build, root, 'HelpersClimb', 3)
            play(build, root, 'HelpersBlock', 0)
            play(build, root, 'HelpersPull', 0)
            play(build, root, 'HelpersCross', 0)
            play(build, root, 'HelpersCeiling', 0)
            play(build, root, 'HelpersEdge', 3)
            play(build, root, 'HelpersActive', 3)
            play(build, root, 'HelpersWar', 3)
            play(build, root, 'HelpersTeam', 3)
            play(build, root, 'HelpersWeapons', 3)
            play(build, root, 'HelpersZone', 0)
            play(build, root, 'HelpersFall', 0)
            play(build, root, 'GuardWall', 0)
            play(build, root, 'Wall', 3, practice=True)
            play(build, root, 'Laser', 3)
            play(build, root, 'Laser', 3, laser=True)
