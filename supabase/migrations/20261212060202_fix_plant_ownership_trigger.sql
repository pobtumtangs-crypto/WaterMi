CREATE OR REPLACE FUNCTION public.prevent_ownership_reassignment()
 RETURNS trigger
 LANGUAGE plpgsql
 SET search_path TO ''
AS $function$
BEGIN
  IF NEW.user_id IS DISTINCT FROM OLD.user_id THEN
    RAISE EXCEPTION 'user_id is immutable';
  END IF;
  -- plants has no plant_id field. Prepare this expression only for checkups.
  IF TG_TABLE_SCHEMA = 'public' AND TG_TABLE_NAME = 'checkups' THEN
    IF NEW.plant_id IS DISTINCT FROM OLD.plant_id THEN
      RAISE EXCEPTION 'plant_id is immutable';
    END IF;
  END IF;
  RETURN NEW;
END;
$function$;
