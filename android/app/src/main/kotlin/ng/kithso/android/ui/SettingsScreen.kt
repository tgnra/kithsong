package ng.kithso.android.ui

import android.Manifest
import android.content.Context
import android.content.Intent
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.provider.Settings
import android.text.format.Formatter
import androidx.activity.compose.LocalActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.clickable
import ng.kithso.core.LibraryStats
import ng.kithso.android.data.LibrarySource
import androidx.compose.runtime.collectAsState
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.WindowInsetsSides
import androidx.compose.foundation.layout.add
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.only
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBars
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import ng.kithso.android.AppSettings
import ng.kithso.android.KithsongApp
import ng.kithso.android.archive.ExportLibraryRow
import ng.kithso.core.NativeCore
import ng.kithso.android.R
import coil3.SingletonImageLoader
import java.io.File
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * The app's settings, with what's worth knowing about the library and the device on top: the
 * library's numbers ([source]), and the device's storage, Kithsong's share of it and what's in
 * [libraryDir], with the art cache to clear. In a sync group, [binCount] is how many deletes the
 * recycle bin holds, under Storage; null leaves it out. On the phone, [customise] has the main
 * screen's options, which the other layouts haven't. In a wide page the library's numbers and
 * the storage go side by side.
 */
@Composable
fun SettingsScreen(
    settings: AppSettings,
    source: LibrarySource,
    libraryDir: File,
    bottomPadding: Dp,
    onLicenses: () -> Unit,
    onBack: () -> Unit,
    binCount: Int? = null,
    onRecycleBin: () -> Unit = {},
    onRunScrollTest: () -> Unit = {},
    customise: CustomiseOptions? = null,
) {
    val context = LocalContext.current
    val library by source.library.collectAsState()
    // Null only until first read, as the cards show placeholders until then.
    val stats by produceState<LibraryStats?>(null, library) { value = source.stats() }
    // The art cache's Clear measures everything again.
    var cleared by remember { mutableIntStateOf(0) }
    val storage by produceState<DeviceStorage?>(null, library, cleared) {
        value = withContext(Dispatchers.IO) { context.measureStorage() }
    }
    val listState = rememberLazyListState()
    val drag = rememberCustomiseDrag(listState, customise)
    val libraryColumn = @Composable {
        SettingsHeading(stringResource(R.string.stats_title))
        LibraryStatsCard(stats)
    }
    val storageColumn = @Composable {
        SettingsHeading(stringResource(R.string.settings_storage))
        StorageCard(storage)
        StorageRows(libraryDir, binCount, onRecycleBin, cleared) { cleared++ }
    }
    Surface(color = MaterialTheme.colorScheme.surface, modifier = Modifier.fillMaxSize()) {
        BoxWithConstraints(Modifier.fillMaxSize()) {
            val wide = maxWidth >= WideSettings
            LazyColumn(
                state = listState,
                contentPadding = pageSides()
                    .add(WindowInsets(bottom = bottomPadding))
                    .asPaddingValues(),
                modifier = Modifier.fillMaxSize(),
            ) {
                item(key = "header") { ScreenHeader(stringResource(R.string.settings), onBack) }

                if (wide) {
                    item(key = "overview") {
                        Row(verticalAlignment = Alignment.Top) {
                            Column(Modifier.weight(1f)) { libraryColumn() }
                            Column(Modifier.weight(1f)) { storageColumn() }
                        }
                    }
                } else {
                    item(key = "library") { libraryColumn() }
                    item(key = "storage") { storageColumn() }
                }

                if (customise != null) customiseItems(customise, drag)

                item(key = "scrobbling") {
                    SettingsHeading(stringResource(R.string.scrobbling))
                    ScrobblingSettings((context.applicationContext as KithsongApp).scrobbling)
                }

                // Notifications are the only permission asked for at run time, from API 33.
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) item(key = "permissions") {
                    SettingsHeading(stringResource(R.string.settings_permissions))
                    PermissionRow(
                        Manifest.permission.POST_NOTIFICATIONS,
                        stringResource(R.string.permission_notifications),
                        allowed = stringResource(R.string.permission_notifications_allowed),
                        denied = stringResource(R.string.permission_notifications_denied),
                        asked = { settings.askedForNotifications },
                        onAsk = { settings.askedForNotifications = true },
                    )
                }

                item(key = "testing") { TestingSettings(onRunScrollTest) }

                item(key = "about") { About(onLicenses) }
            }
        }
    }
}

/**
 * Under the storage chart: the library's size, exporting it, the recycle bin if [binCount]
 * isn't null, and the art cache, which [onCleared] says has been cleared; [cleared] counts
 * how often, to measure it again.
 */
@Composable
private fun StorageRows(libraryDir: File, binCount: Int?, onRecycleBin: () -> Unit, cleared: Int, onCleared: () -> Unit) {
    val context = LocalContext.current
    val libraryBytes by produceState<Long?>(null) { value = withContext(Dispatchers.IO) { folderSize(libraryDir) } }
    ListItem(
        headlineContent = { Text(stringResource(R.string.storage_library)) },
        supportingContent = {
            Text(
                libraryBytes?.let { stringResource(R.string.storage_library_size, Formatter.formatShortFileSize(context, it)) }
                    ?: stringResource(R.string.measuring),
            )
        },
    )
    ExportLibraryRow((context.applicationContext as KithsongApp).archiver)
    // What was deleted here since the last sync, which can still be restored.
    if (binCount != null) ListItem(
        leadingContent = { Icon(Icons.Delete, contentDescription = null) },
        headlineContent = { Text(stringResource(R.string.recycle_bin)) },
        supportingContent = {
            Text(
                if (binCount > 0) pluralStringResource(R.plurals.recycle_bin_summary, binCount, binCount)
                else stringResource(R.string.recycle_bin_summary_empty),
            )
        },
        modifier = Modifier.clickable(onClick = onRecycleBin),
    )
    val cacheBytes by produceState<Long?>(null, cleared) {
        value = withContext(Dispatchers.IO) { SingletonImageLoader.get(context).diskCache?.size ?: 0 }
    }
    val scope = rememberCoroutineScope()
    ListItem(
        headlineContent = { Text(stringResource(R.string.storage_art_cache)) },
        supportingContent = {
            Text(
                cacheBytes?.let { stringResource(R.string.storage_art_cache_size, Formatter.formatShortFileSize(context, it)) }
                    ?: stringResource(R.string.measuring),
            )
        },
        trailingContent = {
            TextButton(
                onClick = {
                    scope.launch {
                        withContext(Dispatchers.IO) { context.clearArtCache() }
                        onCleared()
                    }
                },
                enabled = (cacheBytes ?: 0) > 0,
            ) { Text(stringResource(R.string.clear)) }
        },
    )
}

/** The app's and the core's versions, on a card under the wordmark, and the licences. */
@Composable
private fun About(onLicenses: () -> Unit) {
    val context = LocalContext.current
    SettingsHeading(stringResource(R.string.settings_about))
    val version = remember { context.packageManager.getPackageInfo(context.packageName, 0).versionName }
    // A debug build says so, as it behaves differently: the core is slower, for one.
    val debug = (context.applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE) != 0
    val versionText = if (debug) R.string.version_debug else R.string.version
    OverviewCard {
        Column {
            // The wordmark is the app's name, its version under it.
            Column(Modifier.semantics(mergeDescendants = true) {}) {
                Wordmark(height = 56.dp, description = stringResource(R.string.app_name))
                Text(
                    stringResource(versionText, version.orEmpty()),
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(start = 4.dp, top = 8.dp),
                )
            }
            Column(Modifier.padding(start = 4.dp, top = 16.dp).semantics(mergeDescendants = true) {}) {
                Text(stringResource(R.string.core_name), style = MaterialTheme.typography.titleMedium)
                Text(
                    stringResource(R.string.version, NativeCore.version()),
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
    }
    ListItem(
        headlineContent = { Text(stringResource(R.string.licenses)) },
        supportingContent = { Text(stringResource(R.string.licenses_text)) },
        trailingContent = { Icon(Icons.ChevronRight, contentDescription = null) },
        modifier = Modifier.clickable(onClick = onLicenses),
    )
}

/** From this width the library's numbers and the storage go side by side. */
private val WideSettings = 600.dp

/**
 * A full screen's header: a back button calling [onBack], and [title] under it, or beside it
 * in a short window. [actions] go at the end of the back button's row. A page the tablet
 * layout's sidebar picked has nothing to go back to, so no back button ([LocalPageChrome]).
 */
@Composable
fun ScreenHeader(title: String, onBack: () -> Unit, actions: @Composable RowScope.() -> Unit = {}) {
    val hasBack = LocalPageChrome.current.back != PageBack.None
    val back = @Composable {
        if (hasBack) {
            IconButton(onClick = onBack, modifier = Modifier.padding(start = 4.dp, top = 4.dp)) {
                Icon(Icons.ArrowBack, contentDescription = stringResource(R.string.back))
            }
        } else {
            Spacer(Modifier.size(12.dp, 8.dp))
        }
    }
    val heading = @Composable { modifier: Modifier ->
        Text(
            title,
            style = MaterialTheme.typography.headlineMedium,
            modifier = modifier.semantics { heading() },
        )
    }
    if (isShortWindow()) {
        Row(
            Modifier.fillMaxWidth().windowInsetsPadding(pageTop()),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            back()
            heading(Modifier.weight(1f).padding(start = 8.dp, top = 4.dp))
            actions()
        }
    } else {
        Column(Modifier.fillMaxWidth().windowInsetsPadding(pageTop())) {
            Row(Modifier.fillMaxWidth().padding(end = 4.dp), verticalAlignment = Alignment.CenterVertically) {
                back()
                Spacer(Modifier.weight(1f))
                actions()
            }
            heading(Modifier.padding(horizontal = 16.dp, vertical = 8.dp))
        }
    }
}

@Composable
fun SettingsHeading(title: String) {
    Text(
        title,
        style = MaterialTheme.typography.titleSmall,
        color = MaterialTheme.colorScheme.primary,
        modifier = Modifier.padding(start = 16.dp, end = 16.dp, top = 24.dp, bottom = 4.dp).semantics { heading() },
    )
}

/**
 * Whether [permission] is granted, checked again whenever the app comes back to the front
 * (it may have been changed in the system settings). Tapping asks for it while the system
 * still allows that, and otherwise opens the app's system settings, where it can be changed.
 * [asked] is whether it has been asked for before, and [onAsk] notes that it's being asked for.
 */
@Composable
private fun PermissionRow(
    permission: String,
    title: String,
    allowed: String,
    denied: String,
    asked: () -> Boolean,
    onAsk: () -> Unit,
) {
    val context = LocalContext.current
    val activity = LocalActivity.current
    var granted by remember { mutableStateOf(context.isGranted(permission)) }
    val lifecycle = LocalLifecycleOwner.current.lifecycle
    DisposableEffect(lifecycle) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_RESUME) granted = context.isGranted(permission)
        }
        lifecycle.addObserver(observer)
        onDispose { lifecycle.removeObserver(observer) }
    }
    val request = rememberLauncherForActivityResult(ActivityResultContracts.RequestPermission()) { granted = it }
    ListItem(
        headlineContent = { Text(title) },
        supportingContent = { Text(if (granted) allowed else denied) },
        modifier = Modifier.clickable(onClickLabel = stringResource(if (granted) R.string.open_app_settings else R.string.allow)) {
            val canAsk = !asked() || activity?.let { ActivityCompat.shouldShowRequestPermissionRationale(it, permission) } == true
            if (!granted && canAsk) {
                onAsk()
                request.launch(permission)
            } else {
                context.openAppSettings()
            }
        },
    )
}

private fun Context.isGranted(permission: String) =
    ContextCompat.checkSelfPermission(this, permission) == PackageManager.PERMISSION_GRANTED

/** The system's settings page for this app, where its permissions can be changed. */
private fun Context.openAppSettings() {
    startActivity(
        Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.fromParts("package", packageName, null))
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
    )
}

private fun Context.clearArtCache() {
    val loader = SingletonImageLoader.get(this)
    loader.memoryCache?.clear()
    loader.diskCache?.clear()
}

