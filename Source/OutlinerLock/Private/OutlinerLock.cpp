#include "Modules/ModuleManager.h"

#include "ActorTreeItem.h"
#include "FolderTreeItem.h"
#include "Input/DragAndDrop.h"
#include "Components/PrimitiveComponent.h"
#include "Editor.h"
#include "Engine/Selection.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/IInputProcessor.h"
#include "Widgets/Views/STreeView.h"
#include "GameFramework/Actor.h"
#include "ISceneOutliner.h"
#include "ISceneOutlinerColumn.h"
#include "ScopedTransaction.h"
#include "SceneOutlinerModule.h"
#include "Styling/AppStyle.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Views/STableRow.h"

namespace OutlinerLock
{
	void Register();
	void Unregister();
	bool IsLocked(const AActor* Actor);
	void SetLocked(AActor* Actor, bool bLocked);
}

#define LOCTEXT_NAMESPACE "OutlinerLock"

namespace
{
	const FName NoPickTag(TEXT("OutlinerNoPick"));

	// Actors this session made unpickable, so undo can give them their picking back.
	TSet<TWeakObjectPtr<AActor>> GUnpicked;

	// A component that is not selectable makes no hit proxy, so clicks go straight through it.
	void ApplyPickable(AActor* Actor, bool bPickable)
	{
		if (bPickable) { GUnpicked.Remove(Actor); } else { GUnpicked.Add(Actor); }
		TInlineComponentArray<UPrimitiveComponent*> Prims(Actor);
		for (UPrimitiveComponent* Prim : Prims)
		{
			if (Prim && Prim->bSelectable != bPickable)
			{
				Prim->bSelectable = bPickable;
				Prim->MarkRenderStateDirty();
			}
		}
	}

	void ApplyAll(UWorld* World)
	{
		if (!World)
		{
			return;
		}
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			if (It->Tags.Contains(NoPickTag))
			{
				ApplyPickable(*It, false);
			}
		}
	}

	// True when the mouse is over a level viewport, i.e. the selection is a viewport click or box select.
	bool IsMouseOverViewport()
	{
		if (!FSlateApplication::IsInitialized())
		{
			return false;
		}
		FSlateApplication& Slate = FSlateApplication::Get();
		const FWidgetPath Path = Slate.LocateWindowUnderMouse(Slate.GetCursorPos(), Slate.GetInteractiveTopLevelWindows());
		for (int32 i = Path.Widgets.Num() - 1; i >= 0; --i)
		{
			const FName Type = Path.Widgets[i].Widget->GetType();
			if (Type == TEXT("SViewport") || Type == TEXT("SLevelViewport"))
			{
				return true;
			}
		}
		return false;
	}

	bool GFiltering = false;

	void FilterSelection(UObject*)
	{
		if (GFiltering || !GEditor || GIsTransacting || !IsMouseOverViewport())
		{
			return;
		}
		USelection* Selection = GEditor->GetSelectedActors();
		TArray<AActor*> Drop;
		for (FSelectionIterator It(*Selection); It; ++It)
		{
			AActor* Actor = Cast<AActor>(*It);
			if (Actor && Actor->Tags.Contains(NoPickTag))
			{
				Drop.Add(Actor);
			}
		}
		if (Drop.Num() == 0)
		{
			return;
		}
		TGuardValue<bool> Guard(GFiltering, true);
		Selection->BeginBatchSelectOperation();
		for (AActor* Actor : Drop)
		{
			GEditor->SelectActor(Actor, false, false, true);
		}
		Selection->EndBatchSelectOperation();
		GEditor->NoteSelectionChange();
	}

	// Locks or unlocks one actor, inside whatever transaction is open.
	void SetActorLocked(AActor* Actor, bool bLocked)
	{
		if (!Actor || Actor->Tags.Contains(NoPickTag) == bLocked)
		{
			return;
		}
		Actor->Modify();
		if (bLocked)
		{
			Actor->Tags.AddUnique(NoPickTag);
		}
		else
		{
			Actor->Tags.Remove(NoPickTag);
		}
		ApplyPickable(Actor, !bLocked);
	}

	// An actor row is locked when its actor is. A folder row is locked when it holds actors and all of them are.
	// Returns 1 locked, 0 unlocked, -1 nothing to lock (an empty folder, a level, the world).
	// Inside a folder (bDeep) the actors attached under an actor count too.
	int32 GetItemLock(const ISceneOutlinerTreeItem& Item, bool bDeep = false)
	{
		int32 State = -1;
		if (const FActorTreeItem* ActorItem = Item.CastTo<FActorTreeItem>())
		{
			const AActor* Actor = ActorItem->Actor.Get();
			State = Actor ? (Actor->Tags.Contains(NoPickTag) ? 1 : 0) : -1;
			if (!bDeep || State == 0)
			{
				return State;
			}
		}
		else if (!Item.IsA<FFolderTreeItem>())
		{
			return -1;
		}
		for (const TWeakPtr<ISceneOutlinerTreeItem>& Weak : Item.GetChildren())
		{
			if (const TSharedPtr<ISceneOutlinerTreeItem> Child = Weak.Pin())
			{
				const int32 ChildState = GetItemLock(*Child, true);
				if (ChildState == 0)
				{
					return 0;
				}
				State = FMath::Max(State, ChildState);
			}
		}
		return State;
	}

	// Locks an actor row, or everything inside a folder row (sub-folders too).
	void SetItemLock(const ISceneOutlinerTreeItem& Item, bool bLocked, bool bDeep = false)
	{
		bDeep = bDeep || Item.IsA<FFolderTreeItem>();
		if (const FActorTreeItem* ActorItem = Item.CastTo<FActorTreeItem>())
		{
			SetActorLocked(ActorItem->Actor.Get(), bLocked);
		}
		for (const TWeakPtr<ISceneOutlinerTreeItem>& Weak : Item.GetChildren())
		{
			if (const TSharedPtr<ISceneOutlinerTreeItem> Child = Weak.Pin(); Child && bDeep)
			{
				SetItemLock(*Child, bLocked, true);
			}
		}
	}

	// Drag down the column to lock or unlock every row the mouse passes over, like the eye column.
	class FLockDragDropOp : public FDragDropOperation
	{
	public:
		DRAG_DROP_OPERATOR_TYPE(FLockDragDropOp, FDragDropOperation)

		bool bLock = true;
		TUniquePtr<FScopedTransaction> Transaction;

		virtual TSharedPtr<SWidget> GetDefaultDecorator() const override { return SNullWidget::NullWidget; }

		static TSharedRef<FLockDragDropOp> New(bool bInLock, TUniquePtr<FScopedTransaction>& InTransaction)
		{
			TSharedRef<FLockDragDropOp> Op = MakeShareable(new FLockDragDropOp);
			Op->bLock = bInLock;
			Op->Transaction = MoveTemp(InTransaction);
			Op->Construct();
			return Op;
		}
	};

	class SLockWidget : public SImage
	{
	public:
		SLATE_BEGIN_ARGS(SLockWidget) {}
		SLATE_END_ARGS()

		void Construct(const FArguments&, TWeakPtr<ISceneOutliner> InOutliner, TWeakPtr<ISceneOutlinerTreeItem> InItem, const STableRow<FSceneOutlinerTreeItemPtr>* InRow)
		{
			WeakOutliner = InOutliner;
			WeakItem = InItem;
			Row = InRow;
			SImage::Construct(SImage::FArguments()
				.Image(this, &SLockWidget::GetLockBrush)
				.ColorAndOpacity(this, &SLockWidget::GetLockColor));
			SetToolTipText(LOCTEXT("RowTip", "Lock / unlock viewport picking. Drag down to set several rows; on a folder it sets everything inside."));
		}

	private:
		int32 GetState() const
		{
			const TSharedPtr<ISceneOutlinerTreeItem> Item = WeakItem.Pin();
			return Item ? GetItemLock(*Item) : -1;
		}

		void Set(bool bLock)
		{
			if (const TSharedPtr<ISceneOutlinerTreeItem> Item = WeakItem.Pin())
			{
				SetItemLock(*Item, bLock);
			}
		}

		virtual FReply OnMouseButtonDown(const FGeometry&, const FPointerEvent& Event) override
		{
			if (Event.GetEffectingButton() != EKeys::LeftMouseButton)
			{
				return FReply::Unhandled();
			}
			const TSharedPtr<ISceneOutliner> Outliner = WeakOutliner.Pin();
			const TSharedPtr<ISceneOutlinerTreeItem> Item = WeakItem.Pin();
			const int32 State = GetState();
			if (!Outliner || !Item || State < 0)
			{
				return FReply::Unhandled();
			}
			const bool bLock = State == 0;
			Transaction.Reset(new FScopedTransaction(bLock ? LOCTEXT("Lock", "Lock actor picking") : LOCTEXT("Unlock", "Unlock actor picking")));
			// Like the eye: a click on a selected row sets every selected row.
			const auto& Tree = Outliner->GetTree();
			if (Tree.IsItemSelected(Item.ToSharedRef()))
			{
				for (const FSceneOutlinerTreeItemPtr& Selected : Tree.GetSelectedItems())
				{
					SetItemLock(*Selected, bLock);
				}
			}
			else
			{
				Set(bLock);
			}
			return FReply::Handled().DetectDrag(SharedThis(this), EKeys::LeftMouseButton);
		}

		virtual FReply OnMouseButtonDoubleClick(const FGeometry& Geometry, const FPointerEvent& Event) override
		{
			return OnMouseButtonDown(Geometry, Event);
		}

		virtual FReply OnMouseButtonUp(const FGeometry&, const FPointerEvent& Event) override
		{
			if (Event.GetEffectingButton() == EKeys::LeftMouseButton)
			{
				Transaction.Reset();
				return FReply::Handled();
			}
			return FReply::Unhandled();
		}

		virtual void OnMouseCaptureLost(const FCaptureLostEvent&) override
		{
			Transaction.Reset();
		}

		virtual FReply OnDragDetected(const FGeometry&, const FPointerEvent& Event) override
		{
			if (Event.IsMouseButtonDown(EKeys::LeftMouseButton))
			{
				return FReply::Handled().BeginDragDrop(FLockDragDropOp::New(GetState() == 1, Transaction));
			}
			return FReply::Unhandled();
		}

		virtual void OnDragEnter(const FGeometry&, const FDragDropEvent& Event) override
		{
			if (const TSharedPtr<FLockDragDropOp> Op = Event.GetOperationAs<FLockDragDropOp>())
			{
				Set(Op->bLock);
			}
		}

		const FSlateBrush* GetLockBrush() const
		{
			return FAppStyle::Get().GetBrush(GetState() == 1 ? "Icons.Lock" : "Icons.Unlock");
		}

		FSlateColor GetLockColor() const
		{
			const int32 State = GetState();
			if (State < 0)
			{
				return FLinearColor::Transparent;
			}
			if (State == 1)
			{
				return IsHovered() ? FSlateColor::UseForeground() : FSlateColor::UseSubduedForeground();
			}
			// Unlocked: shown, like the eye, on hovered and selected rows only.
			bool bSelected = false;
			const TSharedPtr<ISceneOutliner> Outliner = WeakOutliner.Pin();
			const TSharedPtr<ISceneOutlinerTreeItem> Item = WeakItem.Pin();
			if (Outliner && Item)
			{
				bSelected = Outliner->GetTree().IsItemSelected(Item.ToSharedRef());
			}
			return (Row && Row->IsHovered()) || IsHovered() || bSelected ? FSlateColor::UseSubduedForeground() : FSlateColor(FLinearColor::Transparent);
		}

		TWeakPtr<ISceneOutliner> WeakOutliner;
		TWeakPtr<ISceneOutlinerTreeItem> WeakItem;
		const STableRow<FSceneOutlinerTreeItemPtr>* Row = nullptr;
		TUniquePtr<FScopedTransaction> Transaction;
	};

	class FOutlinerLockColumn : public ISceneOutlinerColumn
	{
	public:
		FOutlinerLockColumn(ISceneOutliner& Outliner)
			: WeakOutliner(StaticCastSharedRef<ISceneOutliner>(Outliner.AsShared()))
		{
		}

		static FName GetID() { static const FName ID(TEXT("OutlinerNoPick")); return ID; }

		virtual FName GetColumnID() override { return GetID(); }

		virtual SHeaderRow::FColumn::FArguments ConstructHeaderRowColumn() override
		{
			return SHeaderRow::Column(GetColumnID())
				.FixedWidth(24.f)
				.HAlignHeader(HAlign_Center)
				.VAlignHeader(VAlign_Center)
				.HAlignCell(HAlign_Center)
				.VAlignCell(VAlign_Center)
				.DefaultTooltip(LOCTEXT("HeaderTip", "Pick lock: a locked actor ignores viewport clicks and box selects. It can still be picked here."))
				[
					SNew(SImage)
					.ColorAndOpacity(FSlateColor::UseForeground())
					.Image(FAppStyle::Get().GetBrush("Icons.Lock"))
				];
		}

		virtual const TSharedRef<SWidget> ConstructRowWidget(FSceneOutlinerTreeItemRef TreeItem, const STableRow<FSceneOutlinerTreeItemPtr>& Row) override
		{
			if (!TreeItem->IsA<FActorTreeItem>() && !TreeItem->IsA<FFolderTreeItem>())
			{
				return SNullWidget::NullWidget;
			}
			return SNew(SLockWidget, WeakOutliner, TreeItem, &Row);
		}

	private:
		TWeakPtr<ISceneOutliner> WeakOutliner;
	};

	// UE pins the parents of the top visible row to the top of the Outliner, but its click there only scrolls.
	// A click on a pinned folder (or level) row collapses that folder instead and scrolls back to it.
	class FPinnedRowCollapser : public IInputProcessor
	{
	public:
		virtual void Tick(const float, FSlateApplication&, TSharedRef<ICursor>) override {}

		virtual bool HandleMouseButtonDownEvent(FSlateApplication& Slate, const FPointerEvent& Event) override
		{
			if (Event.GetEffectingButton() != EKeys::LeftMouseButton || Event.IsShiftDown() || Event.IsControlDown())
			{
				return false;
			}
			const FWidgetPath Path = Slate.LocateWindowUnderMouse(Event.GetScreenSpacePosition(), Slate.GetInteractiveTopLevelWindows());
			TSharedPtr<SWidget> Pinned;
			TSharedPtr<SWidget> TreeWidget;
			for (int32 i = Path.Widgets.Num() - 1; i >= 0; --i)
			{
				const TSharedRef<SWidget>& Widget = Path.Widgets[i].Widget;
				const FName Type = Widget->GetType();
				if (!Pinned && Type == TEXT("SListViewPinnedRowWidget"))
				{
					Pinned = Widget;
				}
				else if (Pinned && Type == TEXT("SSceneOutlinerTreeView"))
				{
					TreeWidget = Widget;
					break;
				}
			}
			if (!TreeWidget)
			{
				return false;
			}
			SWidget* RowWidget = FindRow(*Pinned);
			if (!RowWidget)
			{
				return false;
			}
			using FTree = STreeView<FSceneOutlinerTreeItemPtr>;
			using FRow = SMultiColumnTableRow<FSceneOutlinerTreeItemPtr>;
			FTree* Tree = static_cast<FTree*>(TreeWidget.Get());
			const ITableRow* Row = static_cast<const ITableRow*>(static_cast<FRow*>(RowWidget));
			const FSceneOutlinerTreeItemPtr* Item = Tree->ItemFromWidget(Row);
			if (!Item || !Item->IsValid() || !Tree->IsItemExpanded(*Item))
			{
				return false;
			}
			Tree->SetItemExpansion(*Item, false);
			Tree->RequestScrollIntoView(*Item);
			return true;
		}

	private:
		static SWidget* FindRow(SWidget& Widget)
		{
			if (Widget.GetType() == TEXT("SSceneOutlinerPinnedTreeRow"))
			{
				return &Widget;
			}
			FChildren* Children = Widget.GetChildren();
			for (int32 i = 0; Children && i < Children->Num(); ++i)
			{
				if (SWidget* Found = FindRow(Children->GetChildAt(i).Get()))
				{
					return Found;
				}
			}
			return nullptr;
		}
	};

	TSharedPtr<FPinnedRowCollapser> Collapser;

	FDelegateHandle SelectionHandle;	FDelegateHandle MapOpenedHandle;
	FDelegateHandle ActorAddedHandle;
	FDelegateHandle UndoHandle;
}

bool OutlinerLock::IsLocked(const AActor* Actor)
{
	return Actor && Actor->Tags.Contains(NoPickTag);
}

void OutlinerLock::SetLocked(AActor* Actor, bool bLocked)
{
	if (!Actor || IsLocked(Actor) == bLocked)
	{
		return;
	}
	const FScopedTransaction Transaction(bLocked ? LOCTEXT("LockOne", "Lock actor picking") : LOCTEXT("UnlockOne", "Unlock actor picking"));
	SetActorLocked(Actor, bLocked);
}

void OutlinerLock::Register()
{
	FSceneOutlinerModule& Outliner = FModuleManager::LoadModuleChecked<FSceneOutlinerModule>("SceneOutliner");
	Outliner.RegisterDefaultColumnType<FOutlinerLockColumn>(FSceneOutlinerColumnInfo(ESceneOutlinerColumnVisibility::Visible, 1));

	SelectionHandle = USelection::SelectionChangedEvent.AddStatic(&FilterSelection);
	if (FSlateApplication::IsInitialized())
	{
		Collapser = MakeShared<FPinnedRowCollapser>();
		FSlateApplication::Get().RegisterInputPreProcessor(Collapser);
	}
	MapOpenedHandle = FEditorDelegates::OnMapOpened.AddLambda([](const FString&, bool)
	{
		ApplyAll(GEditor ? GEditor->GetEditorWorldContext().World() : nullptr);
	});
	if (GEngine)
	{
		// Undo / redo of a lock, and pasted or duplicated locked actors.
		ActorAddedHandle = GEngine->OnLevelActorAdded().AddLambda([](AActor* Actor)
		{
			if (Actor && Actor->Tags.Contains(NoPickTag))
			{
				ApplyPickable(Actor, false);
			}
		});
	}
	UndoHandle = FEditorDelegates::PostUndoRedo.AddLambda([]()
	{
		for (const TWeakObjectPtr<AActor>& Weak : GUnpicked.Array())
		{
			if (AActor* Actor = Weak.Get(); Actor && !Actor->Tags.Contains(NoPickTag))
			{
				ApplyPickable(Actor, true);
			}
		}
		ApplyAll(GEditor ? GEditor->GetEditorWorldContext().World() : nullptr);
	});
	ApplyAll(GEditor ? GEditor->GetEditorWorldContext().World() : nullptr);
}

void OutlinerLock::Unregister()
{
	USelection::SelectionChangedEvent.Remove(SelectionHandle);
	if (Collapser && FSlateApplication::IsInitialized())
	{
		FSlateApplication::Get().UnregisterInputPreProcessor(Collapser);
	}
	Collapser.Reset();
	FEditorDelegates::OnMapOpened.Remove(MapOpenedHandle);
	FEditorDelegates::PostUndoRedo.Remove(UndoHandle);
	if (GEngine)
	{
		GEngine->OnLevelActorAdded().Remove(ActorAddedHandle);
	}
	if (FSceneOutlinerModule* Outliner = FModuleManager::GetModulePtr<FSceneOutlinerModule>("SceneOutliner"))
	{
		Outliner->UnRegisterColumnType<FOutlinerLockColumn>();
	}
}

#undef LOCTEXT_NAMESPACE

class FOutlinerLockModule : public IModuleInterface
{
public:
	virtual void StartupModule() override { OutlinerLock::Register(); }
	virtual void ShutdownModule() override { OutlinerLock::Unregister(); }
};

IMPLEMENT_MODULE(FOutlinerLockModule, OutlinerLock)
