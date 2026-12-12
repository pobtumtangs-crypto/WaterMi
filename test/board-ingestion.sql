-- Run against the expected project. All fixtures are rolled back inside the DO block.
DO $test$
DECLARE
  owner_id uuid := gen_random_uuid();
  other_id uuid := gen_random_uuid();
  plant_id uuid := gen_random_uuid();
  second_plant_id uuid := gen_random_uuid();
  checkup_id uuid := gen_random_uuid();
  fixture_board text := 'WM-' || upper(left(encode(extensions.gen_random_bytes(3), 'hex'), 6));
  fixture_key text := upper(left(encode(extensions.gen_random_bytes(5), 'hex'), 10));
  fixture_hash text := encode(extensions.digest(fixture_key, 'sha256'), 'hex');
  outcome text;
  readings jsonb;
  seen_at timestamptz;
  original_blynk text;
  changed integer;
BEGIN
  BEGIN
    INSERT INTO auth.users (id) VALUES (owner_id), (other_id);
    INSERT INTO public.plants (id, user_id, name, blynk_token)
      VALUES (plant_id, owner_id, 'WaterMi rollback smoke test', 'synthetic-blynk'),
             (second_plant_id, owner_id, 'WaterMi second rollback fixture', NULL);
    INSERT INTO public.checkups (id, plant_id, user_id, photo, health_score, status, report)
      VALUES (checkup_id, plant_id, owner_id, owner_id || '/' || checkup_id || '.jpg', 70, 'healthy', '{}');
    BEGIN
      UPDATE public.plants SET user_id = other_id WHERE id = plant_id;
      RAISE EXCEPTION 'A plant could be reassigned';
    EXCEPTION WHEN raise_exception THEN
      IF SQLERRM <> 'user_id is immutable' THEN RAISE; END IF;
    END;
    BEGIN
      UPDATE public.checkups SET plant_id = second_plant_id WHERE id = checkup_id;
      RAISE EXCEPTION 'A checkup could be moved to a different plant';
    EXCEPTION WHEN raise_exception THEN
      IF SQLERRM <> 'plant_id is immutable' THEN RAISE; END IF;
    END;

    SET LOCAL ROLE anon;
    IF public.board_report(NULL, NULL) IS DISTINCT FROM 'bad_request'
      OR public.board_report(fixture_board, fixture_key) IS DISTINCT FROM 'not_linked' THEN
      RAISE EXCEPTION 'Invalid or unlinked board was accepted';
    END IF;
    RESET ROLE;

    SET LOCAL ROLE authenticated;
    PERFORM set_config('request.jwt.claim.sub', other_id::text, true);
    UPDATE public.plants SET board_id = fixture_board, board_key_hash = fixture_hash WHERE id = plant_id;
    GET DIAGNOSTICS changed = ROW_COUNT;
    IF changed <> 0 THEN RAISE EXCEPTION 'A different user could link the plant'; END IF;

    PERFORM set_config('request.jwt.claim.sub', owner_id::text, true);
    UPDATE public.plants SET board_id = fixture_board, board_key_hash = fixture_hash WHERE id = plant_id;
    GET DIAGNOSTICS changed = ROW_COUNT;
    IF changed <> 1 THEN RAISE EXCEPTION 'The owner could not link their plant'; END IF;
    RESET ROLE;

    SET LOCAL ROLE anon;
    IF public.board_report(fixture_board, 'wrong-key!') IS DISTINCT FROM 'not_linked' THEN
      RAISE EXCEPTION 'An invalid board credential was accepted';
    END IF;
    outcome := public.board_report(fixture_board, fixture_key, 26.5, 72, 400, 42, 4.1, 80, 2);
    IF outcome IS DISTINCT FROM 'ok' THEN RAISE EXCEPTION 'A valid reading was rejected'; END IF;
    IF public.board_report(fixture_board, fixture_key, 40) IS DISTINCT FROM 'too_soon' THEN
      RAISE EXCEPTION 'An immediate duplicate report was accepted';
    END IF;
    RESET ROLE;

    SET LOCAL ROLE authenticated;
    SELECT sensors, sensors_updated_at, blynk_token INTO readings, seen_at, original_blynk
      FROM public.plants WHERE id = plant_id AND board_seen_at IS NOT NULL
        AND board_interval_min = 2 AND board_battery_pct = 80;
    IF readings #>> '{temperature,value}' IS DISTINCT FROM '26.5'
      OR (readings #>> '{soilMoisture,value}')::numeric IS DISTINCT FROM 42
      OR seen_at IS NULL OR original_blynk IS DISTINCT FROM 'synthetic-blynk' THEN
      RAISE EXCEPTION 'Stored readings, board metadata, or Blynk settings were incorrect';
    END IF;
    RESET ROLE;

    -- Advance only the fixture's timestamp to simulate a report after a missed interval.
    UPDATE public.plants SET board_seen_at = now() - interval '3 minutes' WHERE id = plant_id;
    SET LOCAL ROLE anon;
    IF public.board_report(fixture_board, fixture_key, 99, 65, 500, 45) IS DISTINCT FROM 'ok' THEN
      RAISE EXCEPTION 'A report after a missed interval was rejected';
    END IF;
    RESET ROLE;
    SELECT sensors INTO readings FROM public.plants WHERE id = plant_id;
    IF (readings #>> '{humidity,value}')::numeric IS DISTINCT FROM 65
      OR readings #>> '{temperature,connected}' IS DISTINCT FROM 'false' THEN
      RAISE EXCEPTION 'New readings or out-of-range handling were incorrect';
    END IF;

    RAISE EXCEPTION SQLSTATE 'ZX001' USING MESSAGE = 'Roll back board test fixtures';
  EXCEPTION WHEN SQLSTATE 'ZX001' THEN
    NULL;
  END;
END;
$test$;

SELECT 'Board ingestion, ownership, retry, and Blynk preservation passed. Fixtures rolled back.' AS result;
