"""Issue simulation commands and require the native guest to commit them."""

from threading import Condition, Event

RESET_CYCLE = (1 << 64) - 1


class OfflineCommands:
    def __init__(self, host, sim, *, timeout=3):
        self.timeout = timeout
        self.sim = sim
        self.host = host
        self.idle = Condition()
        self.idle_command = None
        self.boundary = Event()
        self.release_boundary = Event()
        self.boundary_cycle = None
        commands = self

        class Detours(host.Detours):
            def _filetime(self, ptr, *args):
                target = commands.boundary_cycle
                if (target is not None and commands.setting('sim_running') == 1
                        and commands.setting('sim_cycle') == target
                        and not commands.boundary.is_set()):
                    commands.boundary.set()
                    commands.release_boundary.wait(commands.timeout)
                return super()._filetime(ptr, *args)

            def _sleep(self, ms, *args):
                if commands.setting('sim_running') == 0:
                    command = commands.setting('sim_last_command_id')
                    with commands.idle:
                        if commands.idle_command != command:
                            commands.idle_command = command
                            commands.idle.notify_all()
                return super()._sleep(ms, *args)

        sim.detours = Detours()

    def setting(self, key):
        return self.host.rd_u64(self.sim.state + self.sim.ST[key] * 8)

    def send(self, name, target=None):
        sim = self.sim
        if target is not None:
            address = sim.state + sim.ST['sim_target_cycle'] * 8
            self.host.wr_u64(address, target)
        command = sim.cmd_block + sim.CTL['ctl_command'] * 8
        command_id = sim.cmd_block + sim.CTL['ctl_command_id'] * 8
        self.host.wr_u64(command, sim.CMDV[name])
        sim.cmd_id += 1
        self.host.wr_u64(command_id, sim.cmd_id)

    def wait_idle(self, cycle, result=0, target=None):
        command_id = self.sim.cmd_id
        with self.idle:
            reached = self.idle.wait_for(
                lambda: self.idle_command == command_id, timeout=self.timeout)
            if not reached or not self.sim.alive():
                raise RuntimeError(f'command {command_id}: offline guest did not reach idle')
        want = {'sim_last_command_id': command_id, 'sim_cycle': cycle,
                'sim_running': 0, 'sim_test_result': result,
                'sim_short_circuit_component_id_1': 0,
                'sim_short_circuit_component_id_2': 0}
        if target is not None:
            want['sim_target_cycle'] = target
        actual = {name: self.setting(name) for name in want}
        if actual != want:
            raise RuntimeError(f'command commit differs: {actual} != {want}')
        return actual
