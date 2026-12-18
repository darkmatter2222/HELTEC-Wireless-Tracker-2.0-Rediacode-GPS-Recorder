import sys,os,runpy,hashlib,unittest,logging,urllib.request,io
from unittest.mock import patch
from pathlib import Path
import mongomock
from fastapi.testclient import TestClient

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'api'/'vega-tracker-ingest'))
import tracker_ingest_api as api
import car_check

HEADER=b'timestampMs,uSvPerHour,cps,latitude,longitude,deviceId,speedKph,bearingDeg,altitudeM,hdop,event,accuracyM\r\n'
ROW=b'1700000000000,0.125000,7.300,34.0000000,-84.0000000,001122334455,12.00,0.0,222.0,1.00,,5.00\n'
def sha(data):
    return hashlib.sha256(data).hexdigest()

class Ingest(unittest.TestCase):
    def setUp(self):
        logging.disable(logging.CRITICAL)
        mongo = patch.object(api,'MongoClient',mongomock.MongoClient)
        mongo.start()
        self.addCleanup(mongo.stop)
        self.client = self.enterContext(TestClient(api.app)) if hasattr(self,'enterContext') else None
        if self.client is None:
            from contextlib import ExitStack
            stack=ExitStack()
            self.addCleanup(stack.close)
            self.client=stack.enter_context(TestClient(api.app))

    def post(self, data, code=200, digest=None, tracker='esp32-test'):
        r=self.client.post('/ingest/csv',content=data,headers={
            'X-Session-Id':'2023-11-14','X-Tracker-Id':tracker,'X-Firmware':'3.0-rc1',
            'X-Tracker-SHA256':sha(data) if digest is None else digest})
        self.assertEqual(r.status_code,code,r.text)
        self.assertEqual(r.headers.get('X-Tracker-Receipt'),sha(data) if code==200 else None)
        return r.json()

    def part(self, whole, chunk, offset=0, status=200, probe=False, extra=None):
        headers = {"X-Session-Id":"2023-11-14", "X-Tracker-Id":"esp32-test",
                   "X-Firmware":car_check.VERSION, "X-Tracker-Protocol":"file-v1",
                   "X-File-SHA256":sha(whole), "X-File-Bytes":str(len(whole)),
                   "X-Tracker-Offset":str(offset), "X-Tracker-SHA256":sha(chunk),
                   "X-Tracker-Probe":"1" if probe else "0"}
        headers.update(extra or {})
        r = self.client.post("/ingest/csv", content=chunk, headers=headers)
        self.assertEqual(status, r.status_code, r.text)
        if status != 200 or probe:
            self.assertNotIn("X-Tracker-Receipt",r.headers)
            self.assertNotIn("X-File-Receipt",r.headers)
        else:
            self.assertEqual(r.headers["X-Tracker-Protocol"],"file-v1")
            self.assertEqual(r.headers["X-Tracker-Receipt"],sha(chunk))
            self.assertEqual(r.headers.get("X-File-Receipt"),sha(whole) if offset+len(chunk)==len(whole) else None)
        return r

    def test_mixed_legacy_conflict(self):
        self.post(ROW)
        other = ROW.replace(b"0000000,",b"0000001,",1)
        self.post(ROW.replace(b"7.300",b"9.300")+other,409)
        self.assertEqual(api.app.state.samples.count_documents({}),1)
        self.assertEqual(api.app.state.sessions.find_one()["samples"],1)

    def test_mixed_archive_replay(self):
        self.post(ROW)
        whole = ROW.replace(b"7.300",b"9.300")+ROW.replace(b"1700000000000",b"1700000000001")
        for _ in range(3):
            r=self.part(whole,whole)
            self.assertEqual(r.headers["X-Tracker-Review"],"1")
            self.assertEqual(api.app.state.sessions.find_one()["samples"],2)
        self.assertEqual(api.app.state.archive.count_documents({}),1)
        doc=api.app.state.archive.find_one()
        self.assertEqual(doc["data"],whole)
        self.assertEqual(doc["conflictRows"],[0])
        self.assertEqual(api.app.state.samples.find_one({"timestampMs":1700000000000})["cps"],7.3)

    def test_same_ms_gps_event(self):
        data=ROW+b"1700000000000,,,,,001122334455,,,,,GPS_LOST,\n"
        r=self.part(data,data)
        self.assertEqual(r.headers["X-Tracker-Review"],"1")
        self.assertEqual(api.app.state.archive.find_one()["fileRows"],2)

    def test_resume_and_lost_final_ack(self):
        a,b=HEADER+ROW,ROW.replace(b"1700000000000",b"1700000001000")
        def cursor():
            return int(self.part(a+b,b"?",probe=True).headers["X-Tracker-Next"])
        self.assertEqual(cursor(),0)
        self.part(a+b,b,len(a),409)
        self.part(a+b,a)
        self.assertEqual(cursor(),len(a))
        self.part(a+b,b,len(a))
        self.assertEqual(cursor(),len(a))
        self.part(a+b,b,len(a))
        self.assertEqual(api.app.state.archive.count_documents({}),2)
        self.assertEqual(api.app.state.sessions.find_one()["samples"],2)
        self.assertEqual(self.part(b+a,b"?",probe=True).headers["X-Tracker-Next"],"0")

    def test_no_ack_corrupt_prefix(self):
        a,b=HEADER+ROW,ROW.replace(b"1700000000000",b"1700000001000")
        self.part(a+b,a)
        api.app.state.archive.update_one({},{"$set":{"data":b"x"+a[1:]}})
        self.part(a+b,b,len(a),409)
        self.assertFalse(api.app.state.archive.find_one({"verified":True}))

    def test_archive_failure_and_recovery(self):
        with patch.object(api.app.state.archive,"update_one",side_effect=RuntimeError("outage")):
            self.part(ROW,ROW,status=500)
        self.part(ROW,ROW)
        self.assertEqual(api.app.state.sessions.find_one()["samples"],1)
        self.assertTrue(api.app.state.archive.find_one()["verified"])

    def test_history_failure_and_recovery(self):
        with patch.object(api.app.state.uploads,"insert_one",side_effect=RuntimeError("outage")):
            self.part(ROW,ROW,status=500)
        self.part(ROW,ROW)
        self.assertEqual(api.app.state.archive.count_documents({}),1)

    def test_location_mismatch_is_visible(self):
        self.post(ROW)
        api.app.state.samples.update_one({},{"$set":{"loc.coordinates":[-84.000001,34.000001]}})
        self.post(ROW,409)
        self.assertEqual(self.part(ROW,ROW).headers["X-Tracker-Review"],"1")

    def test_preflight_no_write(self):
        self.assertEqual(car_check.preflight(self.client),api._source_id)
        for collection in (api.app.state.samples,api.app.state.archive,api.app.state.uploads):
            self.assertEqual(collection.count_documents({}),0)

    def test_independent_proof(self):
        url="/delivery/"+sha(ROW)
        self.assertEqual(self.client.get(url).status_code,404)
        self.part(ROW,ROW)
        record={"hash":sha(ROW),"bytes":str(len(ROW))}
        self.assertEqual(car_check.check_delivery(self.client,record),dict(sha256=sha(ROW),bytes=len(ROW),rows=1,review=0))
        with self.assertRaises(RuntimeError):
            car_check.check_delivery(self.client,dict(record,bytes="9"))
        api.app.state.archive.update_one({},{"$set":{"data":b"corrupt"}})
        self.assertEqual(self.client.get(url).status_code,409)

    def test_file_envelope(self):
        self.assertEqual(self.client.get("/health").json()["delivery"],"file-v1")
        for field in ["X-Tracker-Protocol","X-File-Bytes","X-Tracker-Offset","X-File-SHA256","X-Tracker-SHA256"]:
            self.part(ROW,ROW,status=400,extra={field:"invalid"})
        self.part(ROW,ROW[:-1],status=422)
        self.part(HEADER,HEADER)

    def traced(self, rid, data=ROW):
        return self.client.post('/ingest/csv',content=data,headers={
            'X-Session-Id':'2023-11-14','X-Tracker-Id':'esp32-test','X-Firmware':'3.0-rc2',
            'X-Request-ID':rid,'X-Tracker-Offset':'8192','X-Tracker-SHA256':sha(data)})

    def test_trace_history(self):
        rid = '01020304-00000001-00000002'
        logging.disable(logging.NOTSET)
        with self.assertLogs(api.log,level='INFO') as events:
            response = self.traced(rid)
        self.assertEqual(response.headers['X-Request-ID'],rid)
        stored = api.app.state.uploads.find_one({'requestId':rid})
        self.assertEqual(stored['offsetBytes'],8192)
        self.assertTrue(all('trace='+rid in line for line in events.output))
        log = ' '.join(events.output)
        self.assertIn('ingest_committed',log)
        self.assertIn('at=tracker_ingest_api.py:',log)
        self.assertIn('status=200',log)
        self.assertNotIn('34.0000000',log)

    def test_trace_validation_and_fallback(self):
        logging.disable(logging.NOTSET)
        with self.assertLogs(api.log,level='INFO') as events:
            r = self.traced('malformed id',ROW[:-1])
        self.assertEqual(r.status_code,422)
        self.assertRegex(r.headers['X-Request-ID'],r'^[a-f0-9]{32}$')
        log=' '.join(events.output)
        self.assertIn('stage=validate',log)
        self.assertIn('_checked_chunk',log)
        self.assertNotIn('malformed id',log)
        self.assertNotEqual(self.client.get('/missing').headers['X-Request-ID'],r.headers['X-Request-ID'])

    def test_metadata_error_trace(self):
        logging.disable(logging.NOTSET)
        with self.assertLogs(api.log,level='INFO') as events, patch.object(
                api.app.state.sessions,'update_one',side_effect=RuntimeError('private-data')):
            r=self.traced('abcd1234-0000000a-00000001')
        self.assertEqual(r.status_code,500)
        self.assertIn('stage=metadata cause=RuntimeError',' '.join(events.output))
        self.assertNotIn('private-data',r.text+' '.join(events.output))
        self.assertNotIn('X-Tracker-Receipt',r.headers)

    def test_concurrent_traces(self):
        from concurrent.futures import ThreadPoolExecutor
        ids=[f'abcdaaaa-00000001-{i:08x}' for i in range(20)]
        def request(rid):
            return self.client.get('/missing',headers={'X-Request-ID':rid}).headers['X-Request-ID']
        with ThreadPoolExecutor(max_workers=5) as pool:
            self.assertEqual(list(pool.map(request,ids)),ids)

    def test_retry_after_lost_response(self):
        self.assertEqual(self.post(HEADER+ROW)['inserted'],1)
        self.assertEqual(self.post(HEADER+ROW)['duplicates'],1)
        self.assertEqual(api.app.state.samples.count_documents({}),1)

    def test_conflicting_same_timestamp(self):
        self.post(ROW)
        self.post(ROW.replace(b'7.300',b'9.300'),409)
        self.post(ROW,409,tracker='esp32-other')

    def test_partial_and_malformed(self):
        for body in [ROW[:-1],ROW+b'bad,row\n',ROW+ROW,ROW.replace(b'7.300',b'nan'),
                     ROW.replace(b'34.0',b'99.0'),ROW.replace(b'12.00',b'bad'),b'\n']:
            self.post(body,422)
        self.assertEqual(api.app.state.samples.count_documents({}),0)

    def test_digest(self):
        self.post(ROW,400,'0'*64)
        self.post(ROW,400,'')
        self.post(HEADER)

    def test_event(self):
        self.post(b'1700000000001,,,,,001122334455,,,,,GPS_LOST,\n')

    def test_commit_without_metadata(self):
        with patch.object(api.app.state.sessions,'update_one',side_effect=RuntimeError('injected')):
            self.post(ROW,500)
        self.post(ROW)
        self.assertEqual(api.app.state.sessions.find_one()['samples'],1)

    @unittest.skipUnless(os.getenv('TRACKER_FIXTURE'), 'run via qualify.py for native replay')
    def test_firmware_bytes(self):
        parts = Path(os.environ['TRACKER_FIXTURE']).read_bytes().split(bytes([0]))
        self.assertEqual(parts.pop(), b'')
        self.assertGreater(len(parts), 19)
        whole=b"".join(parts)
        offset=0
        for i, chunk in enumerate(parts):
            self.part(whole,chunk,offset)
            if i == 18:
                self.assertEqual(self.part(whole,chunk,offset).json()["inserted"], 0)
                self.assertEqual(int(self.part(whole,b"?",probe=True).headers["X-Tracker-Next"]),
                                 offset+len(chunk))
            offset+=len(chunk)
        self.assertEqual(api.app.state.archive.find_one({"verified":True})["fileRows"],3600)
        samples=list(api.app.state.samples.find().sort("timestampMs", 1))
        self.assertEqual([s['timestampMs'] for s in samples],
                         [1700000000000 + 1000*i for i in range(3600)])
        self.assertTrue(all(s['deviceId']=='001122334455' and s['cps']==7.3
                            and s['uSvPerHour']==0.125 and s['latitude']==34
                            and s['longitude']==-84 for s in samples))
        self.assertEqual(api.app.state.sessions.find_one()['samples'],3600)

    def test_existing_api_scripts_in_isolation(self):
        # Run both legacy smoke scripts with HTTP redirected to this in-process
        # client. Even recompute and purge can only affect the disposable mock.
        def request(req):
            if isinstance(req,str):
                req=urllib.request.Request(req)
            self.assertTrue(req.full_url.startswith('http://testserver/'))
            r=self.client.request(req.get_method(),req.full_url,content=req.data,headers=dict(req.header_items()))
            r.raise_for_status()
            stream=io.BytesIO(r.content)
            stream.status=r.status_code
            return stream
        with patch.dict(os.environ,TRACKER_TEST_API='http://testserver'), patch('urllib.request.urlopen',request):
            for path in ['test_api_ingest.py','test_api_recompute.py']:
                runpy.run_path(str(ROOT/'scripts'/path),run_name='__main__')

if __name__=='__main__':
    unittest.main(verbosity=2)
