"""Exercise the actual device runner without serial hardware or network I/O."""
from io import StringIO
import unittest
from unittest.mock import patch
import qualify
import car_check
from download_sessions import main as download

class FakeUSB:
    def __init__(self, **extra):
        self.state=dict(fw=qualify.VERSION, input=1, lost=0, sampleDrops=0, diskDrops=0,
                        recovery=0, storage=1, screen=0, events=0, uptime=5, dispatchMax=4,
                        pollMax=6, uploaded=0, failed=0, ack=0, total=9000, http=0, enabled=1,
                        known=1, clean=0, cleanNet=1, review=0, retained=0, recorded=5, ble=4, fix=1,
                        minHeap=70000, largest=34000, pending=1, samples=0, journal=1, logLost=0, clipped=0, boot="abcdef00", elf="1234567890abcdef")
        self.state.update(extra)
        self.sent=[]

    def write(self, data):
        self.sent.append(data)
        if data==b'UITAP\n':
            self.state['events']+=1
            self.state['screen']=(self.state['screen']+1)%4
        if data==b'SYNC\n':
            self.state.update(ack=9000, http=200, uploaded=1, pending=0, clean=1)

    def readline(self):
        self.state['uptime']+=10
        return ('[DIAG] '+' '.join(f'{k}={v}' for k,v in self.state.items())+'\n').encode()

    def close(self):
        pass

class Runner(unittest.TestCase):
    @patch('qualify.time.sleep',return_value=None)
    def test_navigation(self,_):
        usb=FakeUSB()
        result=qualify.exercise(usb,1000,0,False,StringIO())
        self.assertEqual(result['last']['events'],1000)
        self.assertEqual(set(usb.sent),{b'UITAP\n',b'DIAG\n'})

    def test_partial_serial_reply(self):
        usb=FakeUSB()
        partial=f"[DIAG] fw={qualify.VERSION} uptime=12 screen=".encode()
        with patch.object(usb, "readline", side_effect=[partial, usb.readline()]):
            self.assertEqual(qualify.diagnostic(usb)["screen"],0)
        self.assertEqual(usb.sent,[b"DIAG\n"]*2)

    def test_filtered_evidence(self):
        usb=FakeUSB()
        log=StringIO()
        port=qualify.EvidencePort(usb,log)
        with patch.object(usb,"readline",side_effect=[
                b"[GPS] lat=private\n", b"[POST] trace=123\n",
                b"25,25,ACK,boot=ff seq=2\n", b"--- (100 bytes total) ---\n"]):
            self.assertTrue(port.journal())
        self.assertNotIn("private",log.getvalue())
        self.assertIn("trace=123",log.getvalue())
        self.assertIn("seq=2",log.getvalue())
        self.assertEqual(usb.sent,[b"LOG\n"])

    def test_upload(self):
        self.assertEqual(qualify.exercise(FakeUSB(),4,0,True,StringIO())['sync'],'verified')

    def test_false_success(self):
        for state in [dict(known=0),dict(retained=1),dict(fw='old'),dict(journal=0),dict(logLost=3),dict(clipped=1),dict(lost=1),dict(storage=0),dict(sampleDrops=1),
                      dict(recovery=1),dict(screen=4),dict(pending=0),dict(dispatchMax=101)]:
            with self.subTest(state=state), self.assertRaises(RuntimeError):
                qualify.exercise(FakeUSB(**state),1,0,True,StringIO())

    def test_arrival_without_sync(self):
        class Arrival(FakeUSB):
            delivered = []
            def readline(self):
                n=len(self.sent)
                if n==2:
                    self.state.update(failed=1,stage="association",recorded=12)
                if n in (3,5):
                    cycle=n-1
                    self.delivered.append(dict(trace="abcdef00-00000002-00000001",cycle=str(cycle),net="1"))
                    self.state.update(stage="verified",clean=cycle,uploaded=cycle,pending=0)
                if n==4:
                    self.state.update(recorded=22)
                return super().readline()
        port=Arrival()
        with patch("car_check.time.sleep"), patch("car_check.check_delivery",return_value={"rows":10}):
            evidence=car_check.observe(port,None,1,10,2,StringIO(),True)
        self.assertEqual(len(evidence["proofs"]),2)
        self.assertEqual(set(port.sent),{b"DIAG\n"})

    def test_idle_is_not_arrival(self):
        usb=FakeUSB()
        usb.delivered=[]
        with patch("car_check.time.sleep"), patch("car_check.time.monotonic",side_effect=range(100)):
            with self.assertRaises(TimeoutError):
                car_check.observe(usb,None,1,2,1,StringIO())

    def test_no_automatic_wipe(self):
        with patch('download_sessions.open_port',return_value=FakeUSB()), \
             patch('download_sessions.ls',return_value=[]), patch('download_sessions.wipe') as wipe:
            self.assertEqual(download([]),0)
            wipe.assert_not_called()

if __name__=='__main__':
    unittest.main(verbosity=2)
