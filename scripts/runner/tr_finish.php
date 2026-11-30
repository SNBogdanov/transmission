#!/opt/bin/php-cli
<?php
global $debug;
$debug = true;
global $use_lock;
$use_lock = true;
require_once __DIR__ . '/runner_bootstrap.php';
require_once 'WhisparrAPIClient.php';
require_once 'Netrc.php';
// use whisparr\WhisparrAPIClient;
use Netrc\Netrc;
use Netrc\Exception\ParseException;
use Netrc\Exception\FileNotFoundException;
global $use_lock;
$use_lock = true;


function cachedRpcGet($rpc, $id, $fields = null, bool $useCache = true)
{
    static $cache = array();
    $key = $id . ':' . ($fields === null ? '' : implode(',', $fields));
    if ($useCache && array_key_exists($key, $cache))
        return $cache[$key];
    if (is_null($fields))
        $res = $rpc->get($id);
    else
        $res = $rpc->get($id, $fields);
    $cache[$key] = $res;
    return $res;
}

function scriptPathIsPartial(string $path): bool
{
    return str_ends_with($path, '.part');
}

function scriptParseSize(string $value): float
{
    $value = trim($value);
    if ($value === '')
        return 0.0;
    $unit = strtoupper(substr($value, -1));
    $number = (float) $value;
    return match ($unit)
    {
        'K' => $number * 1024,
        'M' => $number * 1024 * 1024,
        'G' => $number * 1024 * 1024 * 1024,
        'T' => $number * 1024 * 1024 * 1024 * 1024,
        default => $number,
    };
}

function scriptMinFreeSpace($sessArgs, string $dir): float
{
    $rules = $sessArgs->min_free_space ?? [];
    if (!is_array($rules))
        return 0.0;

    $best = 0.0;
    $bestLen = -1;
    foreach ($rules as $rule)
    {
        if (!is_string($rule) || !str_contains($rule, '='))
            continue;
        [$path, $size] = explode('=', $rule, 2);
        $path = rtrim($path, '/\\');
        if ($path === '' || !str_starts_with($dir, $path))
            continue;
        if (strlen($path) > $bestLen)
        {
            $bestLen = strlen($path);
            $best = scriptParseSize($size);
        }
    }
    return $best;
}

function scriptPathDevice(string $path): string
{
    $path = rtrim($path, '/\\');
    while ($path !== '' && !file_exists($path))
    {
        $parent = dirname($path);
        if ($parent === $path || $parent === '.')
            break;
        $path = $parent;
    }
    if ($path === '' || !file_exists($path))
        return '';
    $st = @stat($path);
    return ($st !== false && isset($st['dev'])) ? (string) $st['dev'] : '';
}

function scriptVolumeKey(string $path): string
{
    $path = NormalizeFolder($path);
    if (PHP_OS_FAMILY === 'Windows')
    {
        if (preg_match('@^([A-Za-z]:)@', $path, $m))
            return strtoupper($m[1]);
        if (preg_match('@^(\\\\\\\\[^\\\\/]+\\\\[^\\\\/]+)@', $path, $m))
            return strtolower($m[1]);
    }
    $dev = scriptPathDevice($path);
    return $dev !== '' ? 'dev:' . $dev : '';
}

function scriptSameVolume(string $a, string $b): bool
{
    $a = NormalizeFolder($a);
    $b = NormalizeFolder($b);
    if ($a === $b)
        return true;
    $ka = scriptVolumeKey($a);
    $kb = scriptVolumeKey($b);
    if ($ka !== '' && $ka === $kb)
        return true;

    // Drive letters and UNC paths can point to the same share (T:\ vs
    // \\server\share). Fall back to the filesystem device id.
    $da = scriptPathDevice($a);
    $db = scriptPathDevice($b);
    return $da !== '' && $da === $db;
}

function scriptDataBase($torrent, string $downloadDir, string $incompleteDir): string
{
    $name = (string) ($torrent->name ?? '');
    if ($name === '')
        return '';
    foreach ([$downloadDir, $incompleteDir] as $dir)
    {
        if ($dir === '')
            continue;
        $path = rtrim($dir, '/\\') . DIRECTORY_SEPARATOR . $name;
        if (is_dir($path) || is_file($path))
            return $dir;
    }
    return '';
}

function scriptFilesSource(array $files, string $downloadDir, string $incompleteDir, string $destinationDir = '', string $torrentName = ''): string
{
    foreach ($files as $file)
    {
        $name = (string) ($file['name'] ?? '');
        if ($name === '')
            continue;
        $sub = str_replace(['/', '\\'], DIRECTORY_SEPARATOR, $name);
        foreach (array_filter([$downloadDir, $incompleteDir, $destinationDir]) as $dir)
        {
            foreach (scriptCandidatePaths($dir, $torrentName, $sub) as $path)
            {
                if (is_file($path) || is_file($path . '.part'))
                    return $dir;
            }
        }
    }
    return '';
}

function scriptSpaceAllows($rpc, $torrent, string $dir, $sessArgs, ?string $sourceDir = null): bool
{
    global $ignoreSpaceLimits;
    if (!empty($ignoreSpaceLimits))
        return true;

    $dest = NormalizeFolder($dir);
    $name = (string) ($torrent->name ?? '');
    $src = ($sourceDir !== null && $sourceDir !== '')
        ? $sourceDir
        : scriptDataBase(
            $torrent,
            (string) ($torrent->downloadDir ?? ''),
            (string) ($torrent->incomplete_dir ?? '')
        );
    $dataAlreadyAtDestination = $name !== '' && (is_dir($dest . $name) || is_file($dest . $name));
    if ($dataAlreadyAtDestination || ($src !== '' && scriptSameVolume($src, $dest)))
        return true;
    if ($src === '')
        return true;

    $free = $rpc->freeSpace($dir);
    if ($free === false || $free === null)
        return true;

    $need = (float) ($torrent->totalSize ?? 0);
    return ((float) $free - $need) >= scriptMinFreeSpace($sessArgs, $dir);
}

function scriptList($value): array
{
    if (is_array($value))
        return array_values($value);
    if (is_object($value))
        return array_values(get_object_vars($value));
    return [];
}

function scriptFirstTorrent($res): ?object
{
    $torrents = $res->arguments->torrents ?? [];
    if (is_object($torrents))
    {
        if (isset($torrents->name))
            return $torrents;
        $torrents = array_values(get_object_vars($torrents));
    }
    if (!is_array($torrents) || $torrents === [])
        return null;

    return is_object($torrents[0]) ? $torrents[0] : null;
}

function scriptCandidatePaths(string $dir, string $name, string $sub): array
{
    $base = rtrim($dir, '/\\') . DIRECTORY_SEPARATOR;
    $sub = str_replace(['/', '\\'], DIRECTORY_SEPARATOR, $sub);

    // Transmission file names are usually relative to downloadDir and already
    // include the torrent root for multi-file torrents. Keep the legacy
    // downloadDir/<torrent>/<file> form too.
    return array_values(array_unique([
        $base . $sub,
        $base . $name . DIRECTORY_SEPARATOR . $sub,
    ]));
}

function scriptHasPartFiles(string $dir, string $name): bool
{
    $root = rtrim($dir, '/\\') . DIRECTORY_SEPARATOR . $name;
    if (!is_dir($root))
        return false;

    $it = new RecursiveIteratorIterator(
        new RecursiveDirectoryIterator($root, FilesystemIterator::SKIP_DOTS),
        RecursiveIteratorIterator::SELF_FIRST
    );
    foreach ($it as $item)
    {
        if ($item->isFile() && str_ends_with($item->getFilename(), '.part'))
            return true;
    }
    return false;
}

function scriptRemovePartFiles(string $dir, string $name): void
{
    $root = rtrim($dir, '/\\') . DIRECTORY_SEPARATOR . $name;
    if (!is_dir($root))
        return;

    $it = new RecursiveIteratorIterator(
        new RecursiveDirectoryIterator($root, FilesystemIterator::SKIP_DOTS),
        RecursiveIteratorIterator::SELF_FIRST
    );
    foreach ($it as $item)
    {
        if ($item->isFile() && str_ends_with($item->getFilename(), '.part'))
            @unlink($item->getPathname());
    }
}

function scriptRemoveTempFiles($rpc, $id): void
{
    $res = $rpc->get($id, ['name', 'downloadDir', 'incomplete_dir', 'files', 'fileStats']);
    if (!TransmissionRPC::check_result($res, 'torrents'))
        return;

    $torrent = scriptFirstTorrent($res);
    if ($torrent === null)
        return;

    $files = scriptList($torrent->files ?? []);
    $stats = scriptList($torrent->fileStats ?? []);
    $dirs = array_filter([$torrent->downloadDir ?? null, $torrent->incomplete_dir ?? null]);
    $name = $torrent->name;

    foreach ($dirs as $dir)
    {
        foreach ($files as $i => $file)
        {
            $wanted = $stats[$i]->wanted ?? false;
            foreach (scriptCandidatePaths($dir, $name, $file->name) as $path)
            {
                if (!$wanted && is_file($path))
                    @unlink($path);
                if (is_file($path . '.part'))
                    @unlink($path . '.part');
            }
        }

        // Thumbnails and other generated files are not part of torrent.files.
        scriptRemovePartFiles($dir, $name);
    }
}

function scriptStagingHasData($rpc, $id, bool $includeParts = true): bool
{
    $res = $rpc->get($id, ['name', 'downloadDir', 'incomplete_dir', 'files', 'fileStats']);
    if (!TransmissionRPC::check_result($res, 'torrents'))
        return false;

    $torrent = scriptFirstTorrent($res);
    if ($torrent === null)
        return false;

    $files = scriptList($torrent->files ?? []);
    $stats = scriptList($torrent->fileStats ?? []);
    $dirs = array_filter([$torrent->incomplete_dir ?? null]);
    $name = $torrent->name;

    foreach ($dirs as $dir)
    {
        foreach ($files as $i => $file)
        {
            $wanted = $stats[$i]->wanted ?? false;
            foreach (scriptCandidatePaths($dir, $name, $file->name) as $path)
            {
                if ($wanted && is_file($path))
                    return true;
                if ($includeParts && is_file($path . '.part'))
                    return true;
            }
        }
        if ($includeParts && scriptHasPartFiles($dir, $name))
            return true;
    }
    return false;
}

// Remove a torrent and confirm that the daemon really dropped it. A lost
// torrent-remove request would otherwise leave an imported torrent in the
// queue with its data already moved away.
function scriptRpcRemoveWithRetry($rpc, $id, bool $withFiles, int $attempts = 3): bool
{
    for ($attempt = 0; $attempt < $attempts; $attempt++)
    {
        try
        {
            $rpc->remove($id, $withFiles);
        }
        catch (Throwable $e)
        {
            cprintf("yellow", "torrent-remove failed: " . $e->getMessage() . PHP_EOL);
        }

        try
        {
            $res = $rpc->get(array($id));
            if ($res !== false)
            {
                $torrents = $res->arguments->torrents ?? ($res->torrents ?? null);
                if (is_object($torrents))
                    $torrents = get_object_vars($torrents);
                if (is_array($torrents) && count($torrents) === 0)
                    return true;
            }
        }
        catch (Throwable $e)
        {
            // fall through and retry
        }

        if ($attempt + 1 < $attempts)
            usleep(500000);
    }

    return false;
}

function scriptRemoveIfAllowed($rpc, $id, bool $withFiles = false): void
{
    global $removeTorrentAfterScript, $removeTempFilesAfterScript, $removeAllFilesAfterScript;
    if (!$removeAllFilesAfterScript && !$removeTorrentAfterScript && !$removeTempFilesAfterScript)
        return;
    if ($removeAllFilesAfterScript)
    {
        if (!scriptRpcRemoveWithRetry($rpc, $id, true))
            cprintf("red", "Could not remove torrent [ %4d ] with its files" . PHP_EOL, $id);
        return;
    }
    if (scriptStagingHasData($rpc, $id, !$removeTempFilesAfterScript))
    {
        cprintf("yellow", "Keeping torrent [ %4d ]: data is still in incomplete" . PHP_EOL, $id);
        return;
    }
    if ($removeTempFilesAfterScript)
        scriptRemoveTempFiles($rpc, $id);
    if ($removeTorrentAfterScript)
    {
        if (!scriptRpcRemoveWithRetry($rpc, $id, false))
            cprintf("red", "Could not remove torrent [ %4d ] from the queue" . PHP_EOL, $id);
    }
}

function scriptRemoveEmptySource(string $downloadDir, string $incompleteDir, string $name): void
{
    if ($name === '')
        return;
    foreach (array_unique(array_filter([$downloadDir, $incompleteDir])) as $dir)
    {
        $path = rtrim($dir, '/\\') . DIRECTORY_SEPARATOR . $name;
        if (is_dir($path))
            RemoveEmptyDirectories($path);
    }
}

function scriptReturnWhisparrLeftovers(string $importDir, string $watchedDir): int
{
    if (!is_dir($importDir))
        return 0;
    if (!is_dir($watchedDir))
        @mkdir($watchedDir, 0777, true);
    if (!is_dir($watchedDir))
        return 0;
    $moved = 0;
    $base = rtrim($importDir, '/\\');
    $it = new RecursiveIteratorIterator(
        new RecursiveDirectoryIterator($importDir, FilesystemIterator::SKIP_DOTS),
        RecursiveIteratorIterator::SELF_FIRST
    );
    foreach ($it as $item)
    {
        $relative = substr($item->getPathname(), strlen($base) + 1);
        $target = rtrim($watchedDir, '/\\') . DIRECTORY_SEPARATOR . $relative;
        if ($item->isDir())
        {
            @mkdir($target, 0777, true);
            continue;
        }
        @mkdir(dirname($target), 0777, true);
        if (moveFile($item->getPathname(), $target, false))
            $moved++;
    }
    RemoveEmptyDirectories($importDir);
    return $moved;
}

function scriptRemoveEmptyDestination(string $dir, array &$fulldirs): void
{
    if (!is_dir($dir))
        return;
    $items = array_values(array_diff(@scandir($dir) ?: [], ['.', '..']));
    if ($items === ['descript.ion'])
    {
        @unlink($dir . DIRECTORY_SEPARATOR . 'descript.ion');
        $items = [];
    }
    if (RemoveEmptyDirectories($dir))
        unset($fulldirs[$dir]);
}

function scriptTorrentTopicName($torrent, array $downloadTopics = []): string
{
    $hash = strtolower(trim((string) ($torrent->hashString ?? '')));
    if ($hash !== '' && !empty($downloadTopics[$hash]['name']))
        return trim((string) $downloadTopics[$hash]['name']);

    $name = torrentTopicName($torrent, (string) ($torrent->comment ?? ''));
    return $name !== null ? trim($name) : '';
}

function scriptParseEpisodeMatch($client, string $text, ?string $path = null)
{
    $text = trim($text);
    if ($text === '')
        return false;

    try
    {
        $res = parseEpisode($client, $text, $path);
        if ($res !== false && isset($res->series) && $res->series !== null
            && isset($res->episodes) && is_array($res->episodes) && count($res->episodes) > 0)
            return $res;
    }
    catch (Throwable $e)
    {
        Logger::warning("Whisparr parse failed", ['text' => $text, 'error' => $e->getMessage()]);
    }
    return false;
}

function scriptParseEpisodeIds($res): array
{
    $ids = [];
    foreach ((array) ($res->episodes ?? []) as $episode)
    {
        if (is_object($episode))
        {
            $id = $episode->id ?? null;
            $hasFile = !empty($episode->hasFile);
        }
        elseif (is_array($episode))
        {
            $id = $episode['id'] ?? null;
            $hasFile = !empty($episode['hasFile']);
        }
        else
        {
            $id = null;
            $hasFile = false;
        }
        if ($id !== null && !$hasFile)
            $ids[] = (int) $id;
    }
    return $ids;
}

function scriptMarkEpisodeViewed($client, string $path, array $file, array &$marked): void
{
    if ($client === null || !is_file($path))
        return;
    $names = [pathinfo($path, PATHINFO_BASENAME)];
    $source = (string) ($file['name'] ?? '');
    if ($source !== '')
        $names[] = pathinfo($source, PATHINFO_BASENAME);
    foreach (array_unique($names) as $name)
    {
        $res = scriptParseEpisodeMatch($client, $name, $path);
        if ($res === false)
            continue;
        $ids = array_values(array_diff(scriptParseEpisodeIds($res), $marked));
        if ($ids === [])
            return;
        try
        {
            $client->setEpisodesViewed($ids, true);
        }
        catch (Throwable $e)
        {
            Logger::warning("Whisparr mark viewed failed", ['file' => $name, 'error' => $e->getMessage()]);
            return;
        }
        foreach ($ids as $id)
            $marked[] = $id;
        cprintf("light_green", "Marked %d episode(s) viewed: %s" . PHP_EOL, count($ids), $name);
        return;
    }
}

function scriptMarkTorrentEpisodesViewed($client, $torrent, array $files, string $destinationDir, string $topicName = ''): int
{
    $episodeIds = [];
    $sources = [];

    $mediaCount = 0;
    foreach ($files as $file)
    {
        if (!empty($file['wanted']) && preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, (string) ($file['name'] ?? '')) === 1)
            $mediaCount++;
    }

    $names = [];
    if ($mediaCount <= 1)
    {
        if ($topicName !== '')
            $names[] = $topicName;
        $torrentName = trim((string) ($torrent->name ?? ''));
        if ($torrentName !== '' && strcasecmp($torrentName, $topicName) !== 0)
            $names[] = $torrentName;
    }

    foreach ($names as $name)
    {
        // Пак/сборник по названию не даст одного эпизода — разбираем его файлы.
        if (isPackTitle($name))
            continue;
        $res = scriptParseEpisodeMatch($client, $name);
        if ($res === false)
            continue;
        $ids = scriptParseEpisodeIds($res);
        if ($ids === [])
            continue;
        $episodeIds = array_merge($episodeIds, $ids);
        $sources[] = $name;
        cprintf("light_green", "Whisparr parse recognized \"%s\": %s" . PHP_EOL, $name, printEpisode($res, true));
    }

    $base = rtrim($destinationDir, '/\\') . DIRECTORY_SEPARATOR;
    foreach ($files as $file)
    {
        if (empty($file['wanted']))
            continue;
        $relative = (string) ($file['name'] ?? '');
        if ($relative === '' || preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, $relative) !== 1)
            continue;
        $path = '';
        foreach (array_unique([(string) ($file['niceName'] ?? ''), $relative]) as $candidate)
        {
            if ($candidate === '')
                continue;
            $candidatePath = $base . str_replace(['/', '\\'], DIRECTORY_SEPARATOR, $candidate);
            if (is_file($candidatePath))
            {
                $path = $candidatePath;
                break;
            }
        }
        $text = pathinfo($relative, PATHINFO_BASENAME);
        $res = scriptParseEpisodeMatch($client, $text, $path !== '' ? $path : null);
        if ($res === false)
            continue;
        $ids = scriptParseEpisodeIds($res);
        if ($ids === [])
            continue;
        $episodeIds = array_merge($episodeIds, $ids);
        $sources[] = $text;
        cprintf("light_green", "Whisparr parse recognized file \"%s\": %s" . PHP_EOL, $text, printEpisode($res, true));
    }

    $episodeIds = array_values(array_unique(array_filter(array_map('intval', $episodeIds))));
    if ($episodeIds === [])
        return 0;

    $client->setEpisodesViewed($episodeIds, true);
    cprintf("light_green", "Marked %d episode(s) viewed in Whisparr [ %4d ] %s" . PHP_EOL, count($episodeIds), (int) ($torrent->id ?? 0), (string) ($torrent->name ?? ''));
    Logger::log("Whisparr fallback marked episodes viewed", [
        'torrent' => (string) ($torrent->name ?? ''),
        'episodeIds' => $episodeIds,
        'sources' => $sources,
    ]);
    return count($episodeIds);
}

function scriptTryWhisparrViewedFallback($client, $torrent, array $files, string $destinationDir, string $topicName, int $importedCount, int $failedCount): bool
{
    cprintf("yellow", "Whisparr import incomplete for [ %4d ] %s (imported: %d, failed: %d); trying parse/viewed fallback" . PHP_EOL,
        (int) ($torrent->id ?? 0), (string) ($torrent->name ?? ''), $importedCount, $failedCount);

    try
    {
        $count = scriptMarkTorrentEpisodesViewed($client, $torrent, $files, $destinationDir, $topicName);
    }
    catch (Throwable $e)
    {
        Logger::warning("Whisparr viewed fallback failed", [
            'torrent' => (string) ($torrent->name ?? ''),
            'error' => $e->getMessage(),
        ]);
        $count = 0;
    }

    if ($count <= 0)
    {
        cprintf("light_red", "Whisparr parse fallback found no episodes for [ %4d ] %s" . PHP_EOL, (int) ($torrent->id ?? 0), (string) ($torrent->name ?? ''));
        return false;
    }
    return true;
}

// Tell the daemon that the data now lives in $destinationDir. The call is
// retried and verified through torrent-get, because a lost request would leave
// the torrent pointing at a directory the script has already emptied.
function scriptRpcMoveLocation($rpc, $id, string $destinationDir, int $attempts = 3): bool
{
    $expected = rtrim(str_replace('\\', '/', $destinationDir), '/');

    for ($attempt = 0; $attempt < $attempts; $attempt++)
    {
        try
        {
            $rpc->move($id, $destinationDir, false);
        }
        catch (Throwable $e)
        {
            cprintf("yellow", "torrent-set location failed: " . $e->getMessage() . PHP_EOL);
        }

        try
        {
            $res = $rpc->get(array($id), array('downloadDir'));
            $dir = $res->arguments->torrents[0]->downloadDir ?? null;
            if (is_string($dir) && rtrim(str_replace('\\', '/', $dir), '/') === $expected)
                return true;
        }
        catch (Throwable $e)
        {
            // fall through and retry
        }

        if ($attempt + 1 < $attempts)
            usleep(500000);
    }

    return false;
}

function scriptMoveRoot($rpc, $torrent, string $downloadDir, string $incompleteDir, string $destinationDir, bool $movePartials): bool
{
    global $moveCompleted, $sessArgs, $scriptSpaceBlocked;
    if ($moveCompleted)
        return false;
    $name = $torrent->name;
    $downloadDir = rtrim($downloadDir, '/\\');
    $incompleteDir = rtrim($incompleteDir, '/\\');
    $destinationDir = rtrim($destinationDir, '/\\');

    if (is_dir($downloadDir . DIRECTORY_SEPARATOR . $name) || is_file($downloadDir . DIRECTORY_SEPARATOR . $name))
        $srcBase = $downloadDir;
    elseif (is_dir($incompleteDir . DIRECTORY_SEPARATOR . $name) || is_file($incompleteDir . DIRECTORY_SEPARATOR . $name))
        $srcBase = $incompleteDir;
    else
        return false;

    if ($srcBase === $destinationDir)
        return true;

    if (!scriptSpaceAllows($rpc, $torrent, $destinationDir, $sessArgs, $srcBase))
    {
        $scriptSpaceBlocked[$torrent->id] = true;
        return false;
    }
    unset($scriptSpaceBlocked[$torrent->id]);

    $src = $srcBase . DIRECTORY_SEPARATOR . $name;
    $dst = $destinationDir . DIRECTORY_SEPARATOR . $name;

    // Fast path: a rename on the same filesystem.
    if ($movePartials && @rename($src, $dst))
    {
        if (scriptRpcMoveLocation($rpc, $torrent->id, $destinationDir))
            return true;

        // The daemon still points at the source, so put the data back.
        if (!@rename($dst, $src))
            cprintf("red", "Could not move data back from '%s' to '%s'" . PHP_EOL, $dst, $src);
        return false;
    }

    // Copy phase. The source is kept intact until the daemon has been told
    // about the new location: if anything fails in between, the torrent still
    // has its data where the daemon expects it.
    $copied = array();

    if (is_file($src))
    {
        if (!$movePartials && scriptPathIsPartial($src))
            return false;
        @mkdir(dirname($dst), 0777, true);
        if (!@copy($src, $dst))
            return false;
        $copied[] = $src;
    }
    elseif (is_dir($src))
    {
        $it = new RecursiveIteratorIterator(
            new RecursiveDirectoryIterator($src, FilesystemIterator::SKIP_DOTS),
            RecursiveIteratorIterator::SELF_FIRST
        );
        foreach ($it as $item)
        {
            $rel = substr($item->getPathname(), strlen($src) + 1);
            if (!$movePartials && str_ends_with($rel, '.part'))
                continue;
            $target = $dst . DIRECTORY_SEPARATOR . $rel;
            if ($item->isDir())
            {
                @mkdir($target, 0777, true);
            }
            else
            {
                @mkdir(dirname($target), 0777, true);
                if (!@copy($item->getPathname(), $target))
                {
                    cprintf(
                        "red",
                        "Could not copy '%s' to '%s'; keeping the source data" . PHP_EOL,
                        $item->getPathname(),
                        $target
                    );
                    return false;
                }
                $copied[] = $item->getPathname();
            }
        }
        if ($copied === array())
            return false;
    }
    else
    {
        return false;
    }

    if (!scriptRpcMoveLocation($rpc, $torrent->id, $destinationDir))
    {
        cprintf("red", "torrent-set location failed; keeping the source data in '%s'" . PHP_EOL, $src);
        return false;
    }

    // The daemon knows the destination now, so the source copy may go away.
    foreach ($copied as $path)
        @unlink($path);

    if (is_dir($src))
        RemoveEmptyDirectories($src);

    return true;
}
// Whisparr sometimes reports a failed manual import and still takes the files
// through its own queue a few seconds later. When every file the script moved
// has left the staging directory, the import really happened and the torrent
// must be removed instead of being kept with no data.
function scriptWhisparrTookFiles(array $movedPairs, int $waitAttempts = 3, int $sleepSeconds = 5): bool
{
    if ($movedPairs === array())
        return false;

    for ($attempt = 0; $attempt < $waitAttempts; $attempt++)
    {
        if ($attempt > 0)
            sleep($sleepSeconds);
        foreach ($movedPairs as $pair)
        {
            if (isFile($pair[1]))
                return false;
        }
    }

    return true;
}

$qbHosts = ['samsung-pc', 'sergeybo02', 'transmission'];
$client = getWhisparr();

$payload = runnerTryReadPayload();
$TR_TORRENT_ID = getenv('TR_TORRENT_ID');
$TR_TORRENT_NAME = getenv('TR_TORRENT_NAME');
$TR_TORRENT_DIR = getenv('TR_TORRENT_DIR');
$TR_TORRENT_HASH = getenv('TR_TORRENT_HASH');
$qnap = 'qnap';
$make_txt = (getenv("make_txt") === "1");
$make_jpg = (getenv("make_jpg") === "1");
$make_hash = (getenv("make_hash") === "1");
// exit(0);
//$site = "localhost";
$par = new Parameters();
//$par->setsite("localhost");
$par->addParameter("site", "s|server", "set server", ParameterType::String, ParameterCount::Single, mandatory: Mandatory::Mandatory, default: "localhost")
    ->addParameter("ids", "t|id", "set torrent id", ParameterType::Number, ParameterCount::Multiple, mandatory: Mandatory::Optional, default: ($TR_TORRENT_ID !== false) ? array($TR_TORRENT_ID) : array())
    ->addParameter("MoveReady", "m|move", "move ready files", ParameterType::Boolean)
    ->addParameter("Finish", "f|finish", "finish torrent", ParameterType::Boolean)
    ->addParameter("remove_part", "r|remove", "remove part files", ParameterType::Boolean)
    ->addParameter("makeThumb", "h|thumb", "make thumb", ParameterType::Boolean, default: false)
    ->addParameter("make_jpg", "j|jpg", "create thumbnail image", ParameterType::Boolean, default: $make_jpg)
    ->addParameter("make_txt", "x|txt", "create txt description", ParameterType::Boolean, default: $make_txt)
    ->addParameter("make_hash", "v|sfv", "create sfv checksum", ParameterType::Boolean, default: $make_hash)
    ->addParameter("description", "e|description", "create descriptions via DescriptionMedia", ParameterType::Boolean, default: false)
    ->addParameter("ignore", "i|ignore", "ignore move errors", ParameterType::Boolean, default: false)
    ->addParameter("nospace", "n|nospace", "ignore free space limits", ParameterType::Boolean, default: false)
    ->Process();
$par->setSeed(false);
$par->setInfo(false);

if ($payload !== null)
{
    runnerRequireContext($payload, 'torrent');
    $payloadTorrents = runnerTorrents($payload);
    if ($payloadTorrents !== [])
        $par->ids = runnerSelectedTorrentIds($payload);

    $parameters = runnerParameters($payload);
    $par->remove_part = ($parameters['remove_part'] ?? false) === true;
    $par->makeThumb = ($parameters['make_thumb'] ?? false) === true;
    $par->make_jpg = ($parameters['make_jpg'] ?? false) === true;
    $par->make_txt = ($parameters['make_txt'] ?? false) === true;
    $par->make_hash = ($parameters['make_sfv'] ?? false) === true;
    $par->description = ($parameters['description'] ?? false) === true;
    $par->ignore = ($parameters['ignore'] ?? false) === true;
    $par->nospace = ($parameters['nospace'] ?? false) === true;

    $rpc = runnerRpc($payload);
}
else
{
    $rpc = getTransmission($par->site);
}

$ignoreSpaceLimits = (bool) ($par->nospace ?? false);
$par1 = clone $par;

if (count($par->ids) == 0 && !$par->MoveReady)
{
    cputs("light_red", "No Torrent set" . PHP_EOL);
    exit(1);
}

if ($rpc === null)
{
    cputs("light_red", "No server available" . PHP_EOL);
    exit(1);
}
$isSergeybo02 = strtolower((string) gethostname()) === 'sergeybo02';
$Import = false;
$Imported = false;
$finished = 0;
$torrents_found = 0;
if ($rpc->connected)
{
    $dirs = array();
    $fulldirs = array();
    cputs("light_green", "Connected to " . $rpc->url . PHP_EOL);
    $incomplete_dir = $rpc->incomplete_dir_enabled ? $rpc->incomplete_dir : "";
    $sess = $rpc->sget();
    $sessArgs = $sess->arguments ?? null;
    $moveCompleted = $sessArgs->move_completed_torrents_enabled ?? true;
    $movePartials = $sessArgs->move_partial_files_enabled ?? false;
    $removeTorrentAfterScript = $sessArgs->script_torrent_done_remove_torrent_enabled ?? false;
    $removeTempFilesAfterScript = $sessArgs->script_torrent_done_remove_temp_files_enabled ?? false;
    $removeAllFilesAfterScript = $sessArgs->script_torrent_done_remove_all_files_enabled ?? false;
    $forceFinish = $sessArgs->force_finish_partial_files_enabled ?? false;
    $scriptSpaceBlocked = [];
    $fields1 = array('id', 'name', 'status', 'downloadDir', 'incomplete_dir', 'labels', 'hashString', 'comment', 'topic_name', 'topic_url', 'totalSize');
    $fields = array('id', 'name', 'files', 'fileStats', 'wanted');
    $res = $rpc->get($par->ids, $fields1);
    if (TransmissionRPC::check_result($res, 'torrents'))
    {
        $torrents = scriptList($res->arguments->torrents ?? []);
        $torrents_found = count($torrents);
        $downloadTopics = getDownloadTopics();
        $namesReady = false;
        foreach ($torrents as $torrent)
        {
            $hashKey = strtolower((string) ($torrent->hashString ?? ''));
            $torrentComment = (string) ($torrent->comment ?? '');
            $commentName = torrentTopicName($torrent, $torrentComment);
            $commentUrl = torrentTopicUrl($torrent, $torrentComment);
            $downloadTopic = $hashKey !== '' ? ($downloadTopics[$hashKey] ?? null) : null;
            if ($commentName !== null)
            {
                $downloadTopic = ['name' => $commentName, 'url' => (string) ($commentUrl ?? '')];
                if ($hashKey !== '')
                    $downloadTopics[$hashKey] = $downloadTopic;
            }
            if ($downloadTopic === null && $commentUrl !== null && $commentUrl !== '' && str_contains($commentUrl, 'http'))
            {
                if (!$namesReady)
                {
                    $Names->setDirectory($sript_dir);
                    $namesReady = true;
                }
                $downloadTopic = getNameUrl($commentUrl);
                if (is_array($downloadTopic))
                {
                    if ($hashKey !== '')
                        $downloadTopics[$hashKey] = $downloadTopic;
                    if (!empty($downloadTopic['name']))
                        saveDownloadTopic($hashKey, (string) $downloadTopic['name'], (string) ($downloadTopic['topic_url'] ?? $downloadTopic['url'] ?? ''));
                }
            }
            if (is_array($downloadTopic))
            {
                $topicName = (string) ($downloadTopic['name'] ?? '');
                $topicPack = isTorrentPack($torrent, (isset($torrent->labels) && is_array($torrent->labels)) ? $torrent->labels : [])
                    || isPackTitle($topicName)
                    || isPackTitle((string) $torrent->name);
                if (!$topicPack)
                {
                    $filesRes0 = $rpc->get($torrent->id, ['files']);
                    if (TransmissionRPC::check_result($filesRes0, 'torrents'))
                        $topicPack = torrentMediaCount($filesRes0->arguments->torrents[0]->files ?? []) > 1;
                }
                $recognized = (string) ($downloadTopic['Whisparr'] ?? '');
                if ($recognized === '' && !$topicPack && $topicName !== '' && $client !== null)
                {
                    try
                    {
                        $parsedTopic = parseEpisode($client, $topicName);
                        if ($parsedTopic !== false && isset($parsedTopic->series))
                            $recognized = printEpisode($parsedTopic, true);
                    }
                    catch (Throwable $e)
                    {
                        Logger::warning("Cannot parse saved topic via Whisparr", ['torrent' => $torrent->name, 'error' => $e->getMessage()]);
                    }
                }
                if ($topicPack)
                {
                    // Пак никогда не переименовываем в один эпизод.
                    $packName = packTorrentName($torrent, $topicName);
                    if ($packName !== ''
                        && (isPackTitle($packName) || isPackTitle((string) $torrent->name))
                        && strcasecmp($packName, (string) $torrent->name) !== 0)
                    {
                        $renamed = $rpc->rename($torrent->id, (string) $torrent->name, $packName);
                        if (TransmissionRPC::check_result($renamed))
                        {
                            cprintf("light_green", "Renamed pack torrent [ %4d ] %s -> %s" . PHP_EOL, $torrent->id, $torrent->name, $packName);
                            $torrent->name = $packName;
                        }
                        else
                        {
                            Logger::warning("Cannot rename pack torrent", ['torrent' => $torrent->name, 'pack' => $packName]);
                        }
                    }
                }
                elseif ($recognized !== '' && $recognized !== 'Skip' && strcasecmp($recognized, (string) $torrent->name) !== 0)
                {
                    $filesRes = $rpc->get($torrent->id, ['files']);
                    if (TransmissionRPC::check_result($filesRes, 'torrents'))
                    {
                        $topicFiles = $filesRes->arguments->torrents[0]->files ?? [];
                        if (count($topicFiles) == 1)
                        {
                            $topicExt = pathinfo((string) ($topicFiles[0]->name ?? ''), PATHINFO_EXTENSION);
                            if ($topicExt !== '' && !str_ends_with(strtolower($recognized), '.' . strtolower($topicExt)))
                                $recognized .= '.' . $topicExt;
                        }
                    }
                    $renamed = $rpc->rename($torrent->id, (string) $torrent->name, $recognized);
                    if (TransmissionRPC::check_result($renamed))
                    {
                        cprintf("light_green", "Renamed torrent [ %4d ] %s -> %s" . PHP_EOL, $torrent->id, $torrent->name, $recognized);
                        $torrent->name = $recognized;
                    }
                    else
                    {
                        Logger::warning("Cannot rename torrent after Whisparr recognition", ['torrent' => $torrent->name, 'recognized' => $recognized]);
                    }
                }
            }
            $res1 = cachedRpcGet($rpc, $torrent->id, $fields);
            if (!TransmissionRPC::check_result($res1, 'torrents'))
                continue;
            $res1Torrents = scriptList($res1->arguments->torrents ?? []);
            if ($res1Torrents === [])
                continue;
            $torrent1 = $res1Torrents[0];
            if (!(isset($torrent1->files) && is_array($torrent1->files)))
                continue;

            $par = clone $par1;
            $forceThis = $forceFinish || $par->Finish || (isset($torrent->labels) && is_array($torrent->labels) && in_array('ForceFinish', $torrent->labels));
            $TVShow = false;
            $Sonarr = false;
            $Whisparr = false;
            $Movies = false;
            $DVD = false;
            $Clips = false;
            $TR_TORRENT_ID = $torrent->id;
            $TR_TORRENT_HASH = $torrent->hashString;
            $TR_TORRENT_DIR = NormalizeFolder($torrent->downloadDir);
            $TR_TORRENT_NAME = $torrent->name;
            $TR_TORRENT_COMMENT = $torrent->comment;
            $incomplete_dir = NormalizeFolder($rpc->getStagingDir($torrent));
            $destinationDir = $downloadDir = NormalizeFolder($torrent->downloadDir);
            $Import = preg_match('@.*import[\\\\/]?$@i', $destinationDir) == 1;
            $Whisparr = preg_match('@.*whisparr[\\\\/]?$@i', $destinationDir) == 1;
            $Sonarr = preg_match('@.*sonarr[\\\\/]?$@i', $destinationDir) == 1;
            $Sonarr = $Sonarr || preg_match('@.*sonarr1[\\\\/]?$@i', $destinationDir) == 1;
            $TVShow = preg_match('@.*TV-Show[\\\\/]?$@', $destinationDir) == 1;
            $Movies = preg_match('@.*Movies[\\\\/]?$@', $destinationDir) == 1;
            $Incomplete = preg_match('@.*Incomplete[\\\/]*$@', $destinationDir) == 1;
            $Clips = preg_match('@.*Clips(.\.Hide|.\.Seed)?[\\\\/]?@', $destinationDir) == 1 || $DVD || $Incomplete;
            if (preg_match('@.*import[\\\\/]?$@i', $destinationDir) == 1)
                $par->setFinish(true);
            if (isset($torrent->labels) && is_array($torrent->labels))
            {
                if (in_array('Pack', $torrent->labels) || in_array('Clips', $torrent->labels))
                {
                    $Clips = true;
                }
                if (in_array('Whisparr', $torrent->labels))
                {
                    $Whisparr = true;
                    $Clips = false;
                    $par->setFinish(true);
                }
                if (in_array('Import', $torrent->labels))
                {
                    $Import = true;
                    if (!$Sonarr)
                        $Whisparr = true;
                    $par->setFinish(true);
                }
                if (in_array('Seed', $torrent->labels))
                {
                    $par->setSeed(true);
                }
                else
                {
                    if (in_array('Finish', $torrent->labels))
                    {
                        $par->setFinish(true);
                    }
                    if (in_array('Move', $torrent->labels))
                    {
                        $par->setMoveReady(true);
                    }
                    if (in_array('DVD', $torrent->labels))
                    {
                        $DVD = true;
                    }
                    if (in_array('TV-Show', $torrent->labels))
                    {
                        $TVShow = true;
                    }
                    if (in_array('Movies', $torrent->labels))
                    {
                        $Movies = true;
                    }

                    if (in_array('Hide', $torrent->labels))
                    {
                        if ($Incomplete || $DVD)
                        {
                            $patterns = array();
                            $replacements = array();
                            $patterns[] = "@(.*)Incomplete[\\\/]*$@";
                            if ($DVD)
                                $replacements[] = "$1DVD" . DIRECTORY_SEPARATOR . ".Hide";
                            else
                                $replacements[] = "$1Clips" . DIRECTORY_SEPARATOR . ".Hide";

                            // $downloadDir = 
                            $destinationDir = NormalizeFolder(preg_replace($patterns, $replacements, $destinationDir));
                            // scriptMoveRoot($rpc, $torrent, $downloadDir, $incomplete_dir, $destinationDir, $movePartials);
                        }
                    }
                }
            }
            if ($par->MoveReady)
            {
                $par->setFinish(false);
                $par->setSeed(false);
            }
            if ($par->Finish)
            {
                $par->setSeed(false);
                $patterns = array();
                $replacements = array();
                $patterns[] = "@[/\\\\]\.Seed.*@";
                $replacements[] = "";

                $destinationDir = NormalizeFolder(preg_replace($patterns, $replacements, $destinationDir, count: $count));
            }
            if ($par->Seed)
            {
                if ($Incomplete || $DVD)
                {
                    // printf("%s\n", $destinationDir);
                    $patterns = array();
                    $replacements = array();
                    $patterns[] = "@(.*)Incomplete[\\\/]*$@";
                    if ($DVD)
                        $replacements[] = "$1DVD/.Seed";
                    else
                        $replacements[] = "$1Clips/.Seed";
                    $destinationDir = NormalizeFolder(preg_replace($patterns, $replacements, $destinationDir));
                    // printf("%s\n", $destinationDir);
                    $fulldirs[$destinationDir] = $destinationDir;
                    $par->setInfo(true);
                    $patterns = array();
                    $replacements = array();
                    $patterns[] = "/(.*?)\.(.*)/";
                    $replacements[] = "$1";
                    $destinationDir = NormalizeFolder($destinationDir) . preg_replace($patterns, $replacements, $torrent->name);
                    // printf("%s\n", $destinationDir);
                    scriptMoveRoot($rpc, $torrent, $downloadDir, $incomplete_dir, $destinationDir, $movePartials);
                    $rpc->set($TR_TORRENT_ID, array('trackerList' => ['http://plab.site/ann?uk=BAu0w74uqP']));
                    $rpc->reannounce($TR_TORRENT_ID);
                }
                else
                {
                    $patterns = array();
                    $replacements = array();
                    $patterns[] = "@(.*\.Seed)[\\\\/]?$@";
                    $replacements[] = "$1";
                    $fulldirs[$destinationDir] = $destinationDir;
                    // printf("%s\n", $destinationDir);

                    $par->setInfo(true);
                    preg_replace($patterns, $replacements, $destinationDir, count: $count);
                    if ($count == 1)
                    {
                        $patterns = array();
                        $replacements = array();
                        $patterns[] = "/(.*?)\.(.*)/";
                        $replacements[] = "$1";
                        $destinationDir = NormalizeFolder($destinationDir) . preg_replace($patterns, $replacements, $torrent->name);
                        // printf("%s\n", $destinationDir);
                        scriptMoveRoot($rpc, $torrent, $downloadDir, $incomplete_dir, $destinationDir, $movePartials);
                        $rpc->set($TR_TORRENT_ID, array('trackerList' => ['http://plab.site/ann?uk=BAu0w74uqP']));
                        $rpc->reannounce($TR_TORRENT_ID);
                    }
                }
                $rpc->start_now($TR_TORRENT_ID);
                $new_files = array();
                foreach ($torrent1->files as $i => $file)
                {
                    $fileStat = $torrent1->fileStats[$i];
                    $bytesCompleted = isset($file->bytesCompleted) ? $file->bytesCompleted : 0;
                    $wanted = isset($fileStat->wanted) ? $fileStat->wanted : false;
                    $new_files[$i] = array(
                        "name" => $file->name,
                        "id" => $i,
                        "niceName" => $Movies ? MakeNicePath($file->name, translit: false) : ($TVShow ? MakeNiceSeason(MakeNicePath($file->name, translit: false)) : ($DVD ? MakeNiceDVD($file->name, isFile: true) : ($Clips ? MakeNicePath($file->name, isFile: true) : $file->name))),
                        "length" => $file->length,
                        "bytesCompleted" => $bytesCompleted,
                        "completed" => $bytesCompleted == $file->length,
                        "wanted" => $wanted

                    );
                }
                usort($new_files, function ($a1, $a2)
                {
                    return strcasecmp($a1["name"], $a2["name"]);
                });
                echo ($finished++) ? PHP_EOL : "";
                cputs("light_green", "Torrent marked for seeding [ $TR_TORRENT_ID ] $TR_TORRENT_NAME at " . date("d.m.Y H:i:s") . PHP_EOL);
                $files = array_filter($new_files, function ($value) use ($par): bool
                {
                    return preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, $value['name']) === 1 && $value['wanted'] && $value['completed'];
                });
                // print_r($files);
                $text = "Torrent marked for seeding [ $TR_TORRENT_ID ]" . PHP_EOL . "<b>$TR_TORRENT_NAME</b>" . PHP_EOL;
                if (count($files) == 0 || !$par->makeThumb)
                {
                    TelegramSendMessage($text);
                }
                else
                {
                    $j = generateThumbnails($files, [$destinationDir], false);
                    TelegramSendMessage($text, $j);
                    foreach ($j as $f)
                        unlink($f);
                }

                if ($par->description)
                {
                    $descriptions = array();
                    DescriptionMedia($descriptions, [$destinationDir]);
                    foreach ($descriptions as $description)
                    {
                        $description->flush();
                    }
                }
                continue;
            }


            if (isset($torrent->status))
                $status = $torrent->status;
            else
                $status = TransmissionRPC::TR_STATUS_STOPPED;
            if ($TVShow)
            {
                $par->setInfo(true);
                $par->setFinish(true);
                $patterns = array();
                $replacements = array();
                $patterns[] = "/(.*).[Ss]([0-9]{1,2})E([0-9]{1,2})(.*)/";
                $replacements[] = "$1.$2";
                $patterns[] = "/\./";
                $replacements[] = "_";
                $patterns[] = "/_[0-9]{4}/";
                $replacements[] = "_";
                $patterns[] = "/(.*)_([Ss]?[0-9]+)(.*)/";
                $replacements[] = "$1.$2";
                $patterns[] = "/(.*)\.[Ss]?([0-9]{1,2}$)/";
                if (count($torrent1->files) == 1)
                    // $replacements[] = "$1\\\\$1.$2";
                    $replacements[] = "$1" . DIRECTORY_SEPARATOR . "Season $2";
                else
                    $replacements[] = "$1";
                //var_dump($torrent->name);
                $patterns[] = "/_/";
                $replacements[] = " ";
                $extraName = preg_replace($patterns, $replacements, getNice($torrent->name, debug: false, translit: false));
                // Logger::log("1 " . $destinationDir);
                if ($Incomplete)
                {
                    $patterns = array();
                    $replacements = array();
                    $patterns[] = "@(.*)Incomplete[\\\/]*$@";
                    $replacements[] = "$1TV-Show";
                    $destinationDir = NormalizeFolder(preg_replace($patterns, $replacements, $destinationDir));
                }
                // Logger::log("2 " . $destinationDir);
                if (preg_match("@TV-Show[/\\\\]?$@", $destinationDir) == 0)
                {
                    $destinationDir = NormalizeFolder($destinationDir) . "TV-Show";
                }
                // Logger::log("3 " . $destinationDir);

                if ($extraName != "")
                {
                    if (!str_ends_with($destinationDir, $extraName) && ($torrent->name != $extraName))
                        $destinationDir = NormalizeFolder($destinationDir) . $extraName;
                }
                // Logger::log("4 " . $destinationDir);
            }
            else if ($Movies)
            {
                $par->setInfo(true);
                $patterns = array();
                $replacements = array();
                $patterns[] = "/\./";
                $replacements[] = " ";
                //var_dump($torrent->name);
                if (count($torrent1->files) == 1)
                    // $replacements[] = "$1\\\\$1.$2";
                    $extraName = preg_replace($patterns, $replacements, getNice(pathinfo($torrent->name, PATHINFO_FILENAME), debug: false, translit: false));
                else
                    $extraName = preg_replace($patterns, $replacements, getNice($torrent->name, debug: false, translit: false));
                if ($Incomplete)
                {
                    $patterns = array();
                    $replacements = array();
                    $patterns[] = "@(.*)Incomplete[\\\/]*$@";
                    $replacements[] = "$1Movies";
                    $destinationDir = preg_replace($patterns, $replacements, $destinationDir);
                }
                if (preg_match("@Movies[/\\\\]?$@", $destinationDir) == 0)
                {
                    $destinationDir = NormalizeFolder($destinationDir) . "Movies";
                }

                if ($extraName != "")
                {
                    if (!str_ends_with($destinationDir, $extraName) && ($torrent->name != $extraName))
                        $destinationDir = NormalizeFolder($destinationDir) . $extraName;
                }
            }
            else if ($Incomplete)
            {
                $par->setInfo(true);
                $patterns = array();
                $replacements = array();
                $patterns[] = "@(.*)(Incomplete[\\\/]*)$@";
                if ($DVD)
                    $replacements[] = "$1DVD";
                else if ($Whisparr)
                    $replacements[] = "$1$2Whisparr";
                else
                {
                    $replacements[] = "$1Clips";
                }
                $destinationDir = NormalizeFolder(preg_replace($patterns, $replacements, $destinationDir));
                // global $sript_dir;
                // $f = $sript_dir . DIRECTORY_SEPARATOR . "extra_dir.txt";
                // if (($par->Finish || $par->MoveReady) && is_file($f))
                // {
                //     $destinationDir = $destinationDir . file_get_contents($f);
                // }
                // var_dump($destinationDir);
            }
            else if ($Whisparr)
            {
                $par->setInfo(true);
                $patterns = array();
                $replacements = array();
                $patterns[] = "@(.*)(clips[\\\/]*)$@i";
                $replacements[] = "$1Incomplete" . DIRECTORY_SEPARATOR . "Whisparr";
                $destinationDir = NormalizeFolder(preg_replace($patterns, $replacements, $destinationDir));
            }
            $destinationDir = NormalizeFolder($destinationDir);
            if ($DVD)
            {
                $par->setInfo(true);
                $d1 = getNice($torrent->name);
                $patterns = array();

                $replacements = array();
                $patterns[] = "/(.*?)(\.[0-9]+)([\.0-9\-]*|$)/";
                if (count($torrent1->files) != 1)
                {
                    $replacements[] = "$1";
                    // $patterns[] = "/(.*?)(\.[0-9]+)$/";
                    // // $replacements[] = "$1\\\\$1$2";
                    // $replacements[] = "$1";
                }
                else
                {
                    $d1 = pathinfo($d1, PATHINFO_FILENAME);
                    $replacements[] = "$1\\\\$1$2$3";
                }
                $extraName = MakeNiceDVD($d1);
                $extraName = NormalizeFolder(preg_replace($patterns, $replacements, $extraName));
                if ($extraName != "")
                {
                    if (!str_ends_with($destinationDir, $extraName) && ($torrent->name != $extraName))
                        $destinationDir = NormalizeFolder($destinationDir) . $extraName;
                }

            }
            else if ($Clips)
            {
                $par->setInfo(true);
                global $sript_dir;
                if (!in_array('Hide', is_array($torrent->labels) ? $torrent->labels : []))
                {
                    $f = $sript_dir . DIRECTORY_SEPARATOR . "extra_dir.txt";
                    if (($par->Finish || $par->MoveReady) && is_file($f))
                    {
                        $destinationDir = NormalizeFolder($destinationDir) . file_get_contents($f);
                    }
                }
                $patterns = array();
                $replacements = array();
                $patterns[] = "/(.*?)\.(.*)/";
                $replacements[] = "$1";
                $extraName = preg_replace($patterns, $replacements, $torrent->name);
                $parse = $client->parseSeries($extraName );
                if ($parse !== false && isset($parse->series) && !is_null($parse->series) && isset($parse->series->title))
                {
                    $extraName = $parse->series->title;
                }
                $destinationDir = NormalizeFolder($destinationDir) . $extraName;
            }
            if ($Whisparr && preg_match('@Whisparr[\\\\/]?$@i', $destinationDir) == 1)
            {
                $par->setInfo(true);
                $extraName = "";
                $parse = parseSeries($client, $torrent->name);
                if ($parse !== false && isset($parse->series) && !is_null($parse->series) && isset($parse->series->title) && $parse->series->title != "")
                {
                    $extraName = $parse->series->title;
                }
                if ($extraName != "" && !str_ends_with(NormalizeFolder($destinationDir), $extraName) && $torrent->name != $extraName)
                {
                    $destinationDir = NormalizeFolder($destinationDir) . NormalizeFolder($extraName);
                }
            }
            $destinationDir = NormalizeFolder($destinationDir);
            $whisparrWatchedDir = '';
            $whisparrImportRoot = '';
            if ($Whisparr && $Import)
            {
                $staging = rtrim(str_replace('\\', '/', $destinationDir), '/');
                if (preg_match('@^(.*)/Whisparr\.Import(?:/(.*))?$@i', $staging, $m) === 1)
                {
                    // The torrent is already in staging: map the tail back onto
                    // the watched folder instead of nesting Whisparr.Import again.
                    $whisparrImportRoot = $m[1] . '/Whisparr.Import';
                    $whisparrWatchedDir = $m[1] . '/Whisparr' . (!empty($m[2]) ? '/' . $m[2] : '');
                    $destinationDir = NormalizeFolder($staging);
                }
                else
                {
                    $whisparrWatchedDir = $staging;
                    $whisparrImportRoot = dirname(dirname($staging)) . '/Whisparr.Import';
                    $destinationDir = NormalizeFolder($whisparrImportRoot . '/' . basename($staging));
                }
                $whisparrWatchedDir = rtrim($whisparrWatchedDir, '/\\');
                $whisparrImportRoot = rtrim($whisparrImportRoot, '/\\');
            }
            if ($par->Info)
                $fulldirs[$destinationDir] = $destinationDir;
            // var_dump($fulldirs);
            //var_dump($destinationDir);
            //print_r($torrent->files);
            $new_files = array();
            foreach ($torrent1->files as $i => $file)
            {
                $fileStat = $torrent1->fileStats[$i];
                $bytesCompleted = isset($file->bytesCompleted) ? $file->bytesCompleted : 0;
                $wanted = isset($fileStat->wanted) ? $fileStat->wanted : false;
                $new_files[$i] = array(
                    "name" => $file->name,
                    "id" => $i,
                    "niceName" => $Movies ? MakeNicePath($file->name) : ($TVShow ? MakeNiceSeason(MakeNicePath($file->name)) : ($DVD ? MakeNiceDVD($file->name, isFile: true) : (($Clips) ? MakeNicePath($file->name, isFile: true) : $file->name))),
                    "length" => $file->length,
                    "bytesCompleted" => $bytesCompleted,
                    "completed" => $bytesCompleted == $file->length,
                    "wanted" => $wanted

                );
            }
            usort($new_files, function ($a1, $a2)
            {
                return strcasecmp($a1["name"], $a2["name"]);
            });
            // print_r($new_files);
            if ($par->MoveReady)
            {
                if (($torrent->status == TransmissionRPC::TR_STATUS_CHECK) || ($torrent->status == TransmissionRPC::TR_STATUS_CHECK_WAIT))
                {
                    cprintf("yellow", "Check is scheduled in torrent  [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    continue;
                }
                if (!in_array(true, array_column($new_files, 'completed')))
                {
                    cprintf("yellow", "No complete files in torrent  [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    continue;
                }
            }
            else if (!$par->Finish)
            {
                if (in_array(false, array_column($new_files, 'completed')))
                {
                    cprintf("yellow", "Not complete torrent  [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    continue;
                }
            }
            // else if ($par->Finish && $par->remove_part)
            // {
            //     if (in_array(false, array_column(array_filter($new_files, 'cmpWanted'), 'completed')) )
            //     {
            //         cputs("yellow", "Some wanted files are not finished" . PHP_EOL);
            //         sleep(5);
            //         continue;
            //     }
            // }
            if (!is_dir($destinationDir))
                mk_dir($destinationDir, 0777, true);

            for ($m = 0, $i = 0; $m <= 0 && $i < 5; $i++, sleep(5))
            {
                $m = $rpc->freeSpace($destinationDir);
            }
            $free_space = ($m !== false) ? printSize($m) : "Unknown";
            $deferredTelegram = null;
            $sendTelegram = static function (string $text, array $files) use (&$deferredTelegram, $Whisparr, $par, $incomplete_dir, $downloadDir): void
            {
                if ($Whisparr && !$par->MoveReady)
                {
                    $deferredTelegram = ['text' => $text, 'files' => $files];
                    return;
                }
                $thumbs = (count($files) > 0 && $par->makeThumb) ? generateThumbnails($files, [$incomplete_dir, $downloadDir], $par->Finish) : [];
                TelegramSendMessage($text, $thumbs);
                foreach ($thumbs as $f)
                    @unlink($f);
            };
            if ($par->MoveReady)
            {
                echo ($finished++) ? PHP_EOL : "";
                cprintf("light_green", "Move ready torrent [ $TR_TORRENT_ID ] $TR_TORRENT_NAME at " . date("d.m.Y H:i:s") . PHP_EOL . "Destination => $destinationDir ($free_space)" . PHP_EOL);
                $text = "Move ready torrent [ $TR_TORRENT_ID ]" . PHP_EOL . "<b>$TR_TORRENT_NAME</b>" . PHP_EOL . "$destinationDir ($free_space)" . PHP_EOL;
                $files = array_filter($new_files, function ($value) use ($par): bool
                {
                    //                    return preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, $value['name']) === 1 && $value['wanted'] && $value['completed'];
                    return $value['wanted'] && $value['completed'];
                });
                // print_r($files);
                $sendTelegram($text, $files);
            }
            else if (!$par->Finish)
            {
                echo ($finished++) ? PHP_EOL : "";
                cputs("light_green", "Finish torrent [ $TR_TORRENT_ID ] $TR_TORRENT_NAME at " . date("d.m.Y H:i:s") . PHP_EOL . "Destination => $destinationDir ($free_space)" . PHP_EOL);
                $text = "Finish torrent [ $TR_TORRENT_ID ]" . PHP_EOL . "<b>$TR_TORRENT_NAME</b>" . PHP_EOL . "$destinationDir ($free_space)" . PHP_EOL;
                $files = array_filter($new_files, function ($value) use ($par): bool
                {
                    return preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, $value['name']) === 1 && $value['wanted'] && $value['completed'];
                });
                $sendTelegram($text, $files);
            }
            else if ($par->Finish)
            {
                echo ($finished++) ? PHP_EOL : "";
                cputs("light_green", "Finish torrent [ $TR_TORRENT_ID ] $TR_TORRENT_NAME at " . date("d.m.Y H:i:s") . PHP_EOL . "Destination => $destinationDir ($free_space)" . PHP_EOL);
                $text = "Finish torrent [ $TR_TORRENT_ID ]" . PHP_EOL . "<b>$TR_TORRENT_NAME</b>" . PHP_EOL . "$destinationDir ($free_space)" . PHP_EOL;
                $files = array_filter($new_files, function ($value) use ($par): bool
                {
                    return preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, $value['name']) === 1 && $value['wanted'];
                });
                $sendTelegram($text, $files);
            }
            // exit(0);
            if (in_array($status, array(TransmissionRPC::TR_STATUS_CHECK, TransmissionRPC::TR_STATUS_CHECK_WAIT)))
            {
                cprintf("yellow", "Check is scheduled in torrent  [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                continue;
            }
            // If the data is still in staging, move it here when the daemon's
            // completion move is disabled. Keep the torrent if the move is
            // blocked by min-free-space or fails.
            $stagingHasData = is_dir($incomplete_dir . $torrent->name)
                || (isset($torrent1->files[0]) && (is_file($incomplete_dir . $torrent1->files[0]->name)
                    || is_file($incomplete_dir . $torrent1->files[0]->name . '.part')));
            if ($stagingHasData && NormalizeFolder($downloadDir) !== NormalizeFolder($incomplete_dir)
                && !$par->Finish && !$forceThis)
            {
                if ($moveCompleted && !$par->MoveReady)
                {
                    cprintf("yellow", "Waiting for Transmission to move [ %4d ] %s from incomplete" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    continue;
                }

                if (!$par->MoveReady)
                {
                    cprintf("light_green", "Moving [ %4d ] %s from incomplete to %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME, $destinationDir);
                    if (!scriptMoveRoot($rpc, $torrent, $downloadDir, $incomplete_dir, $destinationDir, $movePartials))
                    {
                        cprintf("yellow", "Not enough free space or move failed [ %4d ] %s: keeping torrent and data" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                        continue;
                    }

                    cprintf("light_green", "Moved [ %4d ] %s to %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME, $destinationDir);
                    // Do not remove torrent in move-ready mode
                    continue;
                }
            }
            if ($status != TransmissionRPC::TR_STATUS_STOPPED)
                $rpc->stop($TR_TORRENT_ID);
            // if (!($Clips || $TVShow || $Movies || $par->MoveReady || $par->Finish || $Sonarr))
            if (!($Clips || $TVShow || $Movies || $par->MoveReady || $par->Finish || $Whisparr || $Sonarr))
            {
                exit(0);
            }
            if ($Whisparr && !$par->MoveReady)
            {
                $files = array_filter($new_files, function ($value): bool
                {
                    return $value['wanted'];
                });

                if (!(isset($torrent1->files) && is_array($torrent1->files)))
                    continue;

                $files1 = array_filter($torrent1->files, function ($file)
                {
                    return preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, $file->name) === 1;
                });
                if (!$Whisparr && (count($files1) == 1) && count($torrent1->files) > 1)
                {
                    $file = array_first($files1)->name;

                    $rpc->rename($torrent->id, $file, $torrent->name . "." . pathinfo($file, PATHINFO_EXTENSION));
                    $res1 = cachedRpcGet($rpc, $torrent->id, $fields, false);
                    // print_r($res1);
                    if (!TransmissionRPC::check_result($res1, 'torrents'))
                        continue;
                    $res1Torrents = scriptList($res1->arguments->torrents ?? []);
                    if ($res1Torrents === [])
                        continue;
                    $torrent1 = $res1Torrents[0];
                    if (!(isset($torrent1->files) && is_array($torrent1->files)))
                        continue;
                    $new_files = array();
                    foreach ($torrent1->files as $i => $file)
                    {
                        $fileStat = $torrent1->fileStats[$i];
                        $bytesCompleted = isset($file->bytesCompleted) ? $file->bytesCompleted : 0;
                        $wanted = isset($fileStat->wanted) ? $fileStat->wanted : false;
                        $new_files[$i] = array(
                            "name" => $file->name,
                            "id" => $i,
                            "niceName" => $Movies ? MakeNicePath($file->name) : ($TVShow ? MakeNiceSeason(MakeNicePath($file->name)) : ($DVD ? MakeNiceDVD($file->name, isFile: true) : (($Clips) ? MakeNicePath($file->name, isFile: true) : $file->name))),
                            "length" => $file->length,
                            "bytesCompleted" => $bytesCompleted,
                            "completed" => $bytesCompleted == $file->length,
                            "wanted" => $wanted

                        );
                    }
                    usort($new_files, function ($a1, $a2)
                    {
                        return strcasecmp($a1["name"], $a2["name"]);
                    });
                }
                $spaceSource = scriptFilesSource($new_files, NormalizeFolder($downloadDir), $incomplete_dir, $destinationDir, (string) ($torrent->name ?? ''));
                if (!scriptSpaceAllows($rpc, $torrent, $destinationDir, $sessArgs, $spaceSource))
                {
                    cputs("yellow", "Not enough free space for " . $torrent->name . PHP_EOL);
                    continue;
                }
                $sourceDirs = array_values(array_unique(array_filter([
                    NormalizeFolder($torrent->downloadDir),
                    $incomplete_dir,
                    $destinationDir,
                ])));
                $missingCount = 0;
                $movedPairs = array();
                $moveFailed = 0;
                $torrentName = (string) ($torrent->name ?? '');
                foreach ($new_files as $file)
                {
                    $isMedia = preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, (string) $file['name']) === 1;
                    $found = false;
                    $sourceFile = null;
                    foreach ($sourceDirs as $dir)
                    {
                        foreach (scriptCandidatePaths($dir, $torrentName, (string) $file['name']) as $candidate)
                        {
                            foreach ([$candidate, $candidate . ".part"] as $fname)
                            {
                                if (str_ends_with($fname, '.part') && !$movePartials && !$forceThis)
                                    continue;
                                if (!isFile($fname))
                                    continue;
                                $sourceFile = $fname;
                                break 3;
                            }
                        }
                    }
                    if ($sourceFile !== null)
                    {
                        $found = true;
                        if ($file['wanted'])
                        {
                            $dest = $destinationDir . $file['name'];
                            if ($sourceFile !== $dest)
                            {
                                if (!moveFile($sourceFile, $dest, false))
                                {
                                    $moveFailed++;
                                    cprintf("light_red", "Failed to move %s => %s" . PHP_EOL, $sourceFile, $dest);
                                }
                                else
                                {
                                    $movedPairs[] = array($sourceFile, $dest);
                                }
                            }
                        }
                        elseif ($removeTempFilesAfterScript || $removeAllFilesAfterScript)
                        {
                            @unlink($sourceFile);
                        }
                    }
                    if (!$found && !empty($file['wanted']) && $isMedia)
                    {
                        $missingCount++;
                        cprintf("light_red", "Source file not found for move: %s (checked: %s)" . PHP_EOL,
                            $file['name'], implode(', ', $sourceDirs));
                    }
                }
                if ($moveFailed > 0)
                {
                    // Keep the data in one place the daemon knows about: put the
                    // files that already moved back before giving up.
                    foreach ($movedPairs as $pair)
                        @moveFile($pair[1], $pair[0], false);
                    cprintf(
                        "light_red",
                        "Move to '%s' failed; restored %d file(s) and kept the torrent at '%s'" . PHP_EOL,
                        $destinationDir,
                        count($movedPairs),
                        NormalizeFolder($torrent->downloadDir)
                    );
                    continue;
                }

                if ($deferredTelegram !== null)
                {
                    $thumbs = (count($deferredTelegram['files']) > 0 && $par->makeThumb)
                        ? generateThumbnails($deferredTelegram['files'], [$destinationDir], $par->Finish)
                        : [];
                    TelegramSendMessage($deferredTelegram['text'], $thumbs);
                    foreach ($thumbs as $f)
                        @unlink($f);
                    $deferredTelegram = null;
                }
                if ($Import)
                {
                    cprintf("light_green", "Import torrent to Whisparr  [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    // The data is already in staging and the full file list is in
                    // memory, so the torrent is no longer needed as an iterator.
                    // Drop the queue entry without data: Whisparr must never be able
                    // to delete the staged files through the download client.
                    if ($removeTempFilesAfterScript)
                        scriptRemoveTempFiles($rpc, $TR_TORRENT_ID);
                    if ($removeTorrentAfterScript || $removeAllFilesAfterScript)
                    {
                        if (!scriptRpcRemoveWithRetry($rpc, $TR_TORRENT_ID, false))
                            cprintf("red", "Could not remove torrent [ %4d ] %s from the queue; continuing with the import" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    }
                    else
                    {
                        cprintf("yellow", "Torrent removal is disabled; keeping queue entry [ %4d ] %s and its data" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                        if (!empty($movedPairs) && !scriptRpcMoveLocation($rpc, $TR_TORRENT_ID, $destinationDir))
                            cprintf("light_red", "torrent-set location failed; the data is in '%s'" . PHP_EOL, $destinationDir);
                        continue;
                    }
                    $scanDirs = [];
                    foreach ($new_files as $file)
                    {
                        if (!$file['wanted'])
                            continue;
                        $candidate = $destinationDir . str_replace(['/', '\\'], DIRECTORY_SEPARATOR, $file['name']);
                        if (is_file($candidate))
                        {
                            $scanDirs[dirname($candidate)] = dirname($candidate);
                        }
                    }
                    uasort($scanDirs, function ($a, $b): int
                    {
                        $depth = substr_count(NormalizeFolder($b), DIRECTORY_SEPARATOR) <=> substr_count(NormalizeFolder($a), DIRECTORY_SEPARATOR);
                        if ($depth !== 0)
                        {
                            return $depth;
                        }
                        return strnatcasecmp($a, $b);
                    });
                    $importedCount = 0;
                    $importFailed = 0;
                    foreach ($scanDirs as $scanDir)
                    {
                        $importStats = [];
                        try
                        {
                            $importedCount += import2Whisparr($client, $scanDir, downloadId: $TR_TORRENT_HASH, stats: $importStats);
                        }
                        catch (Throwable $e)
                        {
                            Logger::warning("Whisparr import crashed", ['dir' => $scanDir, 'error' => $e->getMessage()]);
                            $importStats['failed'] = 1;
                        }
                        $importFailed += (int) ($importStats['failed'] ?? 0);
                    }
                    $returnedLeftovers = $whisparrWatchedDir !== ''
                        ? scriptReturnWhisparrLeftovers($destinationDir, $whisparrWatchedDir)
                        : 0;
                    if ($returnedLeftovers > 0)
                        cprintf("yellow", "Returned %d unimported file(s) to %s" . PHP_EOL, $returnedLeftovers, $whisparrWatchedDir);

                    if ($missingCount > 0)
                        cprintf("yellow", "%d wanted file(s) were not found during the move [ %4d ] %s" . PHP_EOL, $missingCount, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    if ($importedCount > 0)
                        cprintf("light_green", "Whisparr imported %d file(s), failed: %d, returned: %d [ %4d ] %s" . PHP_EOL, $importedCount, $importFailed, $returnedLeftovers, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    else if ($scanDirs === [] && $returnedLeftovers === 0)
                        cprintf("yellow", "No staged files found for import [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    else
                        cprintf("light_red", "Whisparr imported nothing (failed: %d); leftovers are in '%s' [ %4d ] %s" . PHP_EOL, $importFailed, $whisparrWatchedDir !== '' ? $whisparrWatchedDir : $destinationDir, $TR_TORRENT_ID, $TR_TORRENT_NAME);

                    // The queue entry is gone and unimported files are back in the
                    // watched folder, so everything left on the move/import path is
                    // temporary and must be removed down to Whisparr.Import itself.
                    scriptRemoveEmptyDestination($destinationDir, $fulldirs);
                    if ($whisparrImportRoot !== '' && is_dir($whisparrImportRoot))
                        RemoveEmptyDirectories($whisparrImportRoot);
                    scriptRemoveEmptySource($downloadDir, $incomplete_dir, $TR_TORRENT_NAME);
                    $Imported = $importedCount > 0;
                    foreach ($qbHosts as $qbHost)
                        removeQbittorrentDuplicate($TR_TORRENT_HASH, host: $qbHost);
                    continue;
                }
                // Whisparr imports from its watched folder on its own; the data is
                // already there, so only drop the queue entry and never the files.
                scriptRemoveIfAllowed($rpc, $TR_TORRENT_ID, false);
                foreach ($qbHosts as $qbHost)
                    removeQbittorrentDuplicate($TR_TORRENT_HASH, host: $qbHost);
                scriptRemoveEmptySource($downloadDir, $incomplete_dir, $TR_TORRENT_NAME);
                continue;
            }
            $removeDir = false;
            if ($Clips || $TVShow || $Movies || $par->MoveReady)
            {
                if (count($new_files) > 0)
                {
                    $media = preg_grep(AdvancedRecursiveDirectoryIterator::mediaMask, array_column($new_files, 'name'));
                    // if ($media != false)
                    // {
                    $media = count($media) == 1;
                    //for ($i = 0; $i < count($new_files); $i++)
                    foreach ($new_files as &$file)
                    {
                        if ($file['wanted'])
                        {
                            if ($par->MoveReady && $Clips && !$media)
                            {
                                $base = pathinfo((string) $file['name'], PATHINFO_BASENAME);
                                $ext = pathinfo($base, PATHINFO_EXTENSION);
                                $parsed = false;
                                if ($client !== null)
                                {
                                    try
                                    {
                                        $parsed = parseEpisode($client, $base);
                                    }
                                    catch (Throwable $e)
                                    {
                                        $parsed = false;
                                    }
                                }
                                $niceDir = pathinfo((string) $file['niceName'], PATHINFO_DIRNAME);
                                $niceBase = $parsed !== false
                                    ? printEpisode($parsed, true) . ($ext !== '' ? '.' . $ext : '')
                                    : pathinfo((string) $file['niceName'], PATHINFO_BASENAME);
                                $file['niceName'] = ($niceDir !== '.' && $niceDir !== '' ? $niceDir . DIRECTORY_SEPARATOR : '') . $niceBase;
                            }
                            if ((!$par->MoveReady) && (@preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, $file['name']) == false))
                            {
                                $file['wanted'] = false;
                                continue;
                            }
                            if ($media && $Clips)
                            {
                                $niceName = $file['niceName'];
                                $path = pathinfo($niceName);
                                if ($path['dirname'] == '.')
                                    continue;
                                $ext = "." . pathinfo($file['name'], PATHINFO_EXTENSION);
                                // if (!array_key_exists('extension', $path))
                                //     $ext = "";
                                // else
                                //     $ext = "." . $path['extension'];
                                $d = preg_replace(AdvancedRecursiveDirectoryIterator::mediaMask, "$1", preg_replace("@[/\\\\].*@", "", $path['dirname']));
                                if ($d == ".")
                                    continue;
                                echo "Old niceName=$niceName" . PHP_EOL;
                                if ($DVD)
                                    $niceName = $d . DIRECTORY_SEPARATOR . $d . $ext;
                                else
                                    $niceName = $d . $ext;
                                $file['niceName'] = $niceName;
                                echo "New niceName=$niceName" . PHP_EOL;
                            }
                            if ($media && ($Whisparr || $Import))
                            {
                                $niceName = $file['niceName'];
                                $path = pathinfo($niceName);
                                if ($path['dirname'] == '.')
                                    continue;
                                $file['niceName'] = $path['basename'];
                                $removeDir = true;
                            }
                        }
                    }
                    unset($file);
                    // }
                }
            }
            $Completed = array();
            $Removed = array();
            $Failed = array();
            $l = 0;
            array_walk($new_files, function ($file) use ($incomplete_dir, $downloadDir, $par, &$l): void
            {
                if ($file['wanted'])
                {
                    if ($par->MoveReady && !$file['completed'])
                    {
                        return;
                    }
                    foreach ([NormalizeFolder($downloadDir), $incomplete_dir] as $dir)
                    {
                        foreach ([$file['name'], $file['name'] . ".part"] as $fname)
                        {
                            if (isFile($dir . $fname))
                            {
                                if (strlen($dir . $fname) > $l)
                                    $l = strlen($dir . $fname);
                            }
                        }
                    }
                }
            });
            $spaceSource = scriptFilesSource($new_files, NormalizeFolder($downloadDir), $incomplete_dir, $destinationDir, (string) ($torrent->name ?? ''));
            if (!scriptSpaceAllows($rpc, $torrent, $destinationDir, $sessArgs, $spaceSource))
            {
                cputs("yellow", "Not enough free space for " . $torrent->name . PHP_EOL);
                continue;
            }
            $viewedEpisodeIds = [];
            foreach ($new_files as $file)
            {
                if ($forceThis && $file['wanted'])
                    $file['completed'] = true;
                if ($file['wanted'] && $par->MoveReady && !$file['completed'])
                {
                    continue;
                }
                foreach ([NormalizeFolder($downloadDir), $incomplete_dir] as $dir)
                {
                    foreach ([$file['name'], $file['name'] . ".part"] as $fname)
                    {
                        if (str_ends_with($fname, '.part') && !$movePartials && !$forceThis)
                            continue;
                        $oldFile = $dir . $fname;
                        $newFile = $destinationDir . $file['niceName'];
                        if (isFile($oldFile))
                        {
                            if ($file['wanted'])
                            {
                                if (moveFile($oldFile, $newFile, length: $l) || $par->ignore)
                                {
                                    $Completed[] = $file["id"];
                                    MakeReadable($newFile);
                                    if (($Clips || $par->MoveReady) && !str_ends_with($fname, '.part'))
                                        scriptMarkEpisodeViewed($client, $newFile, $file, $viewedEpisodeIds);
                                    if ($destinationDir != $downloadDir)
                                    {
                                        if (isFile($oldFile) && $oldFile != $newFile)
                                        {
                                            unlink($oldFile);
                                        }
                                    }
                                }
                                else
                                {
                                    cputs("light_red", "Move failed " . preg_replace("@[\\\\/]@", DIRECTORY_SEPARATOR, $oldFile) . PHP_EOL);
                                    // teeoff();
                                    $Failed[] = $file["id"];
                                }
                            }
                            else
                            {
                                cputs("yellow", "remove " . preg_replace("@[\\\\/]@", DIRECTORY_SEPARATOR, $oldFile) . PHP_EOL);
                                $Removed[] = $file["id"];
                                unlink($oldFile);
                            }
                        }
                    }

                }

            }
            if ($Sonarr)
            {
                $sonarr = getSonarr();
                if ($sonarr !== null)
                {
                    $manualImport = isset($torrent->labels) && is_array($torrent->labels) && in_array('manual', $torrent->labels);
                    if ($manualImport)
                    {
                        cprintf("light_green", "Import torrent to Sonarr  [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                        $scanDir = $destinationDir;
                        foreach ($new_files as $file)
                        {
                            if (!$file['wanted'])
                                continue;
                            $candidate = $destinationDir . str_replace(['/', '\\'], DIRECTORY_SEPARATOR, $file['niceName']);
                            if (is_file($candidate))
                            {
                                $scanDir = dirname($candidate);
                                break;
                            }
                        }
                        import2Sonarr($sonarr, $scanDir);
                        scriptRemoveIfAllowed($rpc, $torrent->id, false);
                        cprintf("light_green", "Torrent removed after Sonarr import  [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    }
                    else
                    {
                        cprintf("yellow", "Sonarr will import it automatically, skip import  [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    }
                }
                $rpc->stop($torrent->id);
                // scriptRemoveIfAllowed($rpc, $torrent->id, false);
                // if ($isSergeybo02)
                foreach ($qbHosts as $qbHost)
                    removeQbittorrentDuplicate($TR_TORRENT_HASH, host: $qbHost);
                exit(0);
            }

            if ($par->MoveReady || count($Failed) > 0)
            {
                if ($Import && $par->MoveReady)
                {
                    cprintf("light_green", "Import torrent to Whisparr  [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                    $scanDirs = [];
                    $missingCount = 0;
                    foreach ($new_files as $file)
                    {
                        if (!$file['wanted'])
                            continue;
                        $candidate = $destinationDir . str_replace(['/', '\\'], DIRECTORY_SEPARATOR, $file['niceName']);
                        if (is_file($candidate))
                        {
                            $scanDirs[dirname($candidate)] = dirname($candidate);
                        }
                        elseif (preg_match(AdvancedRecursiveDirectoryIterator::mediaMask, (string) $file['name']) === 1)
                        {
                            $missingCount++;
                        }
                    }
                    uasort($scanDirs, function ($a, $b): int
                    {
                        $depth = substr_count(NormalizeFolder($b), DIRECTORY_SEPARATOR) <=> substr_count(NormalizeFolder($a), DIRECTORY_SEPARATOR);
                        if ($depth !== 0)
                        {
                            return $depth;
                        }
                        return strnatcasecmp($a, $b);
                    });
                    $importedCount = 0;
                    $importFailed = 0;
                    foreach ($scanDirs as $scanDir)
                    {
                        $importStats = [];
                        try
                        {
                            $importedCount += import2Whisparr($client, $scanDir, downloadId: $TR_TORRENT_HASH, stats: $importStats);
                        }
                        catch (Throwable $e)
                        {
                            Logger::warning("Whisparr import crashed", ['dir' => $scanDir, 'error' => $e->getMessage()]);
                            $importStats['failed'] = 1;
                        }
                        $importFailed += (int) ($importStats['failed'] ?? 0);
                    }
                    $returnedLeftovers = $whisparrWatchedDir !== ''
                        ? scriptReturnWhisparrLeftovers($destinationDir, $whisparrWatchedDir)
                        : 0;
                    if ($returnedLeftovers > 0)
                    {
                        cprintf("yellow", "Returned %d unimported file(s) to %s" . PHP_EOL, $returnedLeftovers, $whisparrWatchedDir);
                        scriptRpcMoveLocation($rpc, $TR_TORRENT_ID, $whisparrWatchedDir);
                    }
                    scriptRemoveEmptyDestination($destinationDir, $fulldirs);
                    if ($importFailed > 0 || $importedCount === 0)
                    {
                        if ($returnedLeftovers === 0 && !empty($movedPairs) && scriptWhisparrTookFiles($movedPairs))
                        {
                            cprintf("light_green", "Whisparr took the files from staging; removing torrent [ %4d ] %s" . PHP_EOL, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                            scriptRemoveIfAllowed($rpc, $TR_TORRENT_ID, false);
                            scriptRemoveEmptyDestination($destinationDir, $fulldirs);
                            scriptRemoveEmptySource($downloadDir, $incomplete_dir, $TR_TORRENT_NAME);
                            continue;
                        }
                        cprintf("light_red", "Whisparr import incomplete (imported: %d, failed: %d); keeping torrent and data [ %4d ] %s" . PHP_EOL, $importedCount, $importFailed, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                        continue;
                    }
                    if ($missingCount > 0)
                    {
                        cprintf("light_red", "Whisparr import skipped: %d source file(s) not found; keeping torrent and data [ %4d ] %s" . PHP_EOL, $missingCount, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                        continue;
                    }
                    if ($returnedLeftovers > 0)
                    {
                        cprintf("yellow", "Unimported file(s) returned to %s; keeping torrent and data [ %4d ] %s" . PHP_EOL, $whisparrWatchedDir, $TR_TORRENT_ID, $TR_TORRENT_NAME);
                        continue;
                    }
                    if ($importedCount > 0 && is_dir($destinationDir . $TR_TORRENT_NAME))
                    {
                        if ($removeAllFilesAfterScript)
                            CleanUpDirectory($destinationDir . $TR_TORRENT_NAME);
                        RemoveEmptyDirectories($destinationDir . $TR_TORRENT_NAME);
                    }
                    scriptRemoveEmptyDestination($destinationDir, $fulldirs);
                    scriptRemoveEmptySource($downloadDir, $incomplete_dir, $TR_TORRENT_NAME);
                }

                if ((count($Completed) > 0) || (count($Removed) > 0))
                {
                    $File = "";
                    foreach ($new_files as $file)
                    {
                        $File = isFile($incomplete_dir . $file['name']) ? $incomplete_dir . $file['name'] :
                            (isFile($incomplete_dir . $file['name'] . ".part") ? $incomplete_dir . $file['name'] . ".part" :
                                (isFile($downloadDir . $file['name']) ? $downloadDir . $file['name'] :
                                    (isFile($downloadDir . $file['name'] . ".part") ? $downloadDir . $file['name'] . ".part" : $File)));
                        if ($File != "")
                            break;
                    }
                    if ($File == "")
                    {
                        $d1 = pathinfo($downloadDir . $new_files[0]['name'], PATHINFO_DIRNAME) . DIRECTORY_SEPARATOR;
                        if (!is_dir($d1))
                            mk_dir($d1, recursive: true);
                        touch($downloadDir . $new_files[0]['name'] . ".part");
                    }
                    // print_r($Completed);
                    if (count($Completed) > 0)
                    {
                        $arguments = array();
                        $arguments['files-unwanted'] = $Completed;
                        $rpc->set($torrent->id, $arguments);
                    }
                    // sleep(5);
                    cputs("light_blue", "Verify torrent" . PHP_EOL);
                    $rpc->verify($torrent->id);
                    if (isset($torrent->labels) && is_array($torrent->labels))
                    {
                        $labels = array_filter($torrent->labels, function ($value) use ($par)
                        {
                            return $value != "Seed";
                        });
                        $rpc->set($torrent->id, ["labels" => $labels]);
                    }
                    if (!($Clips || $TVShow || $Movies || $Whisparr))
                    {
                        continue;
                    }
                }
            }
            else
            {
                cputs("light_blue", "Remove torrent [$TR_TORRENT_ID] $torrent->name" . PHP_EOL);
                scriptRemoveIfAllowed($rpc, $TR_TORRENT_ID, (bool) $removeDir);
                // if ($isSergeybo02)
                foreach ($qbHosts as $qbHost)
                    removeQbittorrentDuplicate($TR_TORRENT_HASH, host: $qbHost);
                if ($Clips || $DVD)
                {
                    echo "Make local list file" . PHP_EOL;
                    $content = "";
                    $lines = array();
                    $line = sprintf("%-101s ", substr($TR_TORRENT_HASH . " " . getNice($torrent->name), 0, 101)) . date("d.m.Y H:i:s") . " $TR_TORRENT_COMMENT";
                    $key = substr($line, 108, 4) . substr($line, 105, 2) . substr($line, 102, 2) . substr($line, 113, 2) . substr($line, 116, 2) . substr($line, 119, 2) . substr($line, 0, 40);
                    $lines[$key] = trim($line);
                    if (isWindows())
                    {
                        $patterns = "@(.*)Incomplete[\\\/]*$@";
                        if ($DVD)
                            $replacements = "$1DVD";
                        else
                            $replacements = "$1Clips";

                        $filename = preg_replace($patterns, $replacements, $downloadDir) . DIRECTORY_SEPARATOR . "list.4.txt";

                    }
                    else
                        $filename = "/share/Video/RSS/list.txt";
                    if (isFile($filename))
                    {
                        $content .= file_get_contents($filename);
                        setReadOnly($filename, true);
                    }
                    foreach (explode("\n", $content) as $line)
                    {
                        if (($line == "\r") || ($line == ""))
                        {
                            //$lines["9999"]=$line;
                            continue;
                        }
                        $key = substr($line, 108, 4) . substr($line, 105, 2) . substr($line, 102, 2) . substr($line, 113, 2) . substr($line, 116, 2) . substr($line, 119, 2) . substr($line, 0, 40);
                        $lines[$key] = trim($line);//substr($line, 0, 121);
                    }
                    ksort($lines, SORT_STRING);

                    $fp = @fopen($filename, 'w');
                    if ($fp !== false)
                    {
                        foreach ($lines as $line)
                        {
                            fputs($fp, $line . PHP_EOL);
                        }
                        fclose($fp);
                    }

                    //setReadOnly($downloadDir.DIRECTORY_SEPARATOR."list.4.txt");
                    $content = "";
                    // Шары для доставки: креды — в _netrc (machine *-smb),
                    // mapDrive() сам берёт их оттуда и не мапит занятые буквы.
                    mapDrive("v", "\\\\qnap\\Video");
                    mapDrive("Z", "\\\\samsung-pc\\Z$");
                    mapDrive("X", "\\\\samsung-pc\\X$");
                    mapDrive("T", "\\\\TrueNas\\Video");

                    if (1 == 0 && (is_dir("v:\\rss\\") || is_dir("t:\\rss\\")))
                    {
                        echo "Make list file" . PHP_EOL;
                        $list = array(
                            $filename,
                            "\\\\samsung-pc\\z$\\Video\\Clips\\list.4.txt",
                            "\\\\samsung-pc\\x$\\Video\\Clips\\list.4.txt",
                            // "\\\\huawei\\h$\\Clips\\list.4.txt",
                            // "\\\\huawei\\h$\\DVD\\list.4.txt",
                            "\\\\sergeybo02\c$\Users\SERGEYBO\Videos\\Clips\\list.4.txt",
                            "\\\\sergeybo02\c$\Users\SERGEYBO\Videos\\DVD\\list.4.txt",
                            "v:\\rss\\list.4.txt",
                            "v:\\rss\\list.txt",
                            "t:\\rss\\list.txt"
                        );
                        if (array_key_exists('HOME', $_ENV) && is_dir($_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps"))
                        {
                            $list[] = $_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps/list.4.txt";
                        }
                        foreach ($list as $l)
                        {
                            if (isFile($l))
                                $content .= file_get_contents($l);
                        }
                        foreach (explode("\n", $content) as $line)
                        {
                            if (($line == "\r") || ($line == ""))
                            {
                                continue;
                            }
                            $key = substr($line, 108, 4) . substr($line, 105, 2) . substr($line, 102, 2) . substr($line, 113, 2) . substr($line, 116, 2) . substr($line, 119, 2) . substr($line, 0, 40);
                            $lines[$key] = trim($line);//substr($line, 0, 121);
                        }
                        ksort($lines, SORT_STRING);
                        $filename = "v:\\rss\\list.4.txt";
                        $fp = @fopen($filename, 'w');
                        if ($fp !== false)
                        {
                            foreach ($lines as $line)
                            {
                                fputs($fp, $line . PHP_EOL);
                            }
                            fclose($fp);
                        }

                        if (array_key_exists('HOME', $_ENV) && is_dir($_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps"))
                        {
                            $filename = $_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps/list.4.txt";
                            $fp = @fopen($filename, 'w');
                            if ($fp !== false)
                            {
                                foreach ($lines as $line)
                                {
                                    fputs($fp, $line . PHP_EOL);
                                }
                                fclose($fp);
                            }
                            $filename = $_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps/list.txt";
                            $fp = @fopen($filename, 'w');
                            if ($fp !== false)
                            {
                                foreach ($lines as $line)
                                {
                                    fputs($fp, $line . PHP_EOL);
                                }
                                fclose($fp);
                            }
                        }



                        //                    file_put_contents("v:\\rss\\list.4.txt",implode(PHP_EOL,$lines));
                    }
                    else
                    {
                        echo "Make list file 2" . PHP_EOL;
                        $list = array(
                            $filename,
                            "\\\\samsung-pc\\z$\\Video\\Clips\\list.4.txt",
                            "\\\\samsung-pc\\x$\\Video\\Clips\\list.4.txt",
                            // "\\\\huawei\\h$\\Clips\\list.4.txt",
                            // "\\\\huawei\\h$\\DVD\\list.4.txt",
                            "\\\\sergeybo02\c$\Users\SERGEYBO\Videos\\Clips\\list.4.txt",
                            "\\\\sergeybo02\c$\Users\SERGEYBO\Videos\\DVD\\list.4.txt",
                        );
                        if (array_key_exists('HOME', $_ENV) && is_dir($_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps"))
                        {
                            $list[] = $_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps/list.4.txt";
                        }
                        foreach ($list as $l)
                        {
                            if (isFile($l))
                                $content .= file_get_contents($l);
                        }
                        foreach (explode("\n", $content) as $line)
                        {
                            if (($line == "\r") || ($line == ""))
                            {
                                continue;
                            }
                            $key = substr($line, 108, 4) . substr($line, 105, 2) . substr($line, 102, 2) . substr($line, 113, 2) . substr($line, 116, 2) . substr($line, 119, 2) . substr($line, 0, 40);
                            $lines[$key] = substr($line, 0, 121);
                        }
                        ksort($lines, SORT_STRING);

                        if (array_key_exists('HOME', $_ENV) && is_dir($_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps"))
                        {
                            $filename = $_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps/list.4.txt";
                            $fp = @fopen($filename, 'w');
                            if ($fp !== false)
                            {
                                foreach ($lines as $line)
                                {
                                    fputs($fp, $line . PHP_EOL);
                                }
                                fclose($fp);
                            }
                            $filename = $_ENV['HOME'] . "/AppData/Local/Microsoft/WindowsApps/list.txt";
                            $fp = @fopen($filename, 'w');
                            if ($fp !== false)
                            {
                                foreach ($lines as $line)
                                {
                                    fputs($fp, $line . PHP_EOL);
                                }
                                fclose($fp);
                            }
                        }
                    }
                }
                if ($incomplete_dir != $destinationDir && is_dir($incomplete_dir . $torrent->name))
                {
                    if ($removeAllFilesAfterScript)
                        CleanUpDirectory($incomplete_dir . $torrent->name);
                    RemoveEmptyDirectories($incomplete_dir . $torrent->name);
                }

                if ($downloadDir != $destinationDir && is_dir($downloadDir . $torrent->name))
                {
                    if ($removeAllFilesAfterScript)
                        CleanUpDirectory($downloadDir . $torrent->name);
                    RemoveEmptyDirectories($downloadDir . $torrent->name);
                }
            }
            if ($status != TransmissionRPC::TR_STATUS_STOPPED && $par->MoveReady)
            {
                $rpc->start($torrent->id);
                cputs("light_blue", "Start torrent" . PHP_EOL);
            }

            if ($par->make_txt || $par->make_jpg || $par->make_hash)
            {
                $dirs[$destinationDir] = $destinationDir;
            }
            //$destinationDir = $downloadDir;
            if ($Incomplete)
            {
                $patterns = array();
                $replacements = array();
                $patterns[] = "@(.*)Incomplete[\\\/]*$@";
                if ($DVD)
                    $replacements[] = "$1DVD";
                elseif ($Movies)
                    $replacements[] = "$1Movies";
                elseif ($TVShow)
                    $replacements[] = "$1TV-Shows";
                else
                    $replacements[] = "$1Clips";

                $destinationDir = preg_replace($patterns, $replacements, $downloadDir);
                // $fulldirs[$destinationDir] = $destinationDir;
            }
        }
    }
    if ((count($dirs) > 0) && ($TVShow || $Movies || $Clips || $DVD || $Whisparr))
    {
        $descriptions = array();
        if ($par->description && ($par->make_txt || $par->make_jpg || $par->make_hash))
        {
            DescriptionMedia($descriptions, array_keys($dirs), $par->make_txt, $par->make_jpg, $par->make_hash);
            foreach ($descriptions as $description)
            {
                $description->flush();
            }
        }
    }
    if ((count($fulldirs) > 0) && $par->Info)
    {
        $descriptions = array();
        if ($par->description)
        {
            DescriptionMedia($descriptions, array_keys($fulldirs));
            foreach ($descriptions as $description)
            {
                $description->flush();
            }
        }
    }
}
if ($Imported)
{
    cputs("light_green", "Check downloaded episodes in Whisparr" . PHP_EOL);
    $client = getWhisparr();
    checkDownloadedEpisodes($client);
}
if ($rpc->connected && $torrents_found == 0)
{
    $ids = count($par->ids) > 0 ? implode(", ", $par->ids) : "(none)";
    cputs("yellow", "No torrents found on " . $rpc->url . " for ids: $ids" . PHP_EOL);
}
cputs("light_green", PHP_EOL . "Done" . PHP_EOL);
exit(0);